#include "cli/driver.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "ast/dump.h"
#include "check/check_fix.h"
#include "check/deterministic_check.h"
#include "check/js_import.h"
#include "check/js_source_rewriter.h"
#include "check/package_audit.h"
#include "check/plant.h"
#include "check/prove_equiv.h"
#include "check/static_checker.h"
#include "check/synth_tests.h"
#include "cli/driver_build_cache.h"
#include "cli/driver_helpers.h"
#include "cli/inspect_cmd.h"
#include "cli/link.h"
#include "cli/lower_checked.h"
#include "cli/lower_proved.h"
#include "cli/run.h"
#include "cli/tfb_inspect.h"
#include "cli/usage.h"
#include "cli/check_source_cmd.h"
#include "cli/verify_lowering_cmd.h"
#include "codegen/backend.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/codegen_report.h"
#include "il/il.h"
#include "il/print.h"
#include "lex/lexer.h"
#include "lower/lower.h"
#include "selfhost/selfhost_library.h"
#include "lower/native_manifest.h"
#include "modules/modules.h"
#include "opt/pipeline/pipeline.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/timings.h"
#include "codegen-brass/size_report.h"
#include "codegen-brass/tier_functions.h"
#include "types/dump.h"
#include "types/infer.h"

namespace bronze::cli {
namespace {

// Wall time per compilation phase, printed to stderr on `--timings`
// (support/timings.h has the reasoning and the timer).
using support::PhaseTimer;

// `--native-manifest <path>`: the JSON `embed::writeNativeManifest` printed
// (lower/native_manifest.h), or a directory of them. Empty path = no natives.
// Every message is a fact about the invocation, reported before compiling.
// The removed `--native-lib` (a link-time library, from the prototype that
// resolved natives at link) arrives here only through a host calling
// runBuild/runIl with the old positional argument, and is refused by name:
// natives bind at load time from the host's registry now, and a library on
// the link line would be a second, silent resolution path.
bool loadNativeManifest(const std::string& manifestPath, const std::string& nativeLibPath,
                        std::optional<lower::NativeManifest>& out, std::string& err) {
    if (!nativeLibPath.empty()) {
        err = "error: the native library argument (--native-lib) was removed: natives are "
              "registered by the host (embed::registerNative) and bound when the module loads, "
              "never linked\n";
        return false;
    }
    if (manifestPath.empty()) return true;
    std::error_code ec;
    std::string loadErr;
    out = std::filesystem::is_directory(manifestPath, ec)
              ? lower::NativeManifest::loadFromDirectory(manifestPath, loadErr)
              : lower::NativeManifest::loadFromFile(manifestPath, loadErr);
    if (!out) {
        err = "error: " + loadErr + "\n";
        return false;
    }
    return true;
}

// The optimiser pipeline (opt/pipeline/pipeline.h) between lowering and the
// backend, for every command that compiles or shows a kept module. False
// with `diags` holding why when the IL failed verification.
bool runOptimizer(il::Module& module, const std::optional<spec::TypeProfile>& profile, bool optStats,
                  DiagnosticSink& diags, size_t threads = 0,
                  bool reportUnprovenGuards = false, const std::string& reportFnFilter = {},
                  bool staticFallback = false, bool fastHarvest = false) {
    opt::OptimizeOptions options;
    options.diags = &diags;
    options.threads = threads;
    options.speculate.staticFallback = staticFallback;
    if (fastHarvest) {
        options.inlining.enabled = false;
        options.maxRounds = 1;
        options.hoistLoops = false;
    }
    options.reportUnprovenGuards = reportUnprovenGuards;
    options.reportFnFilter = reportFnFilter;
    options.speculate.mayOptimize = codegen::tierFilter(module);
    const opt::OptimizeResult result = opt::optimizeModule(module, profile ? &*profile : nullptr, options);
    if (optStats) std::fputs(opt::formatOptimizeStats(result).c_str(), stderr);
    if (!result.unprovenGuardsReport.empty()) std::fputs(result.unprovenGuardsReport.c_str(), stderr);
    return result.ok;
}

}  // namespace

int runTypes(const std::string& sourcePath, std::string* outString,
             const std::vector<modules::ModuleRoot>& moduleRoots,
             const std::string& importMapPath, const modules::CompileSettings& settings) {
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions moduleOptions{moduleRoots, importMapPath};
    moduleOptions.settings = settings;
    auto astModule = modules::loadProgram(sourcePath, sources, diags, moduleOptions);
    if (!astModule) {
        std::string msg = diags.render(sources);
        if (outString) *outString = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    auto inferred = types::inferModule(*astModule, diags);
    if (diags.hasErrors() || !inferred) {
        std::string msg = diags.render(sources);
        if (outString) *outString = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    // The loader's warnings — a dynamic import() it did not follow, a dropped
    // annotation — are as much this command's answer as the types are.
    reportWarnings(diags, sources);
    std::string printed = types::dump(*inferred);
    if (outString) {
        *outString = printed;
    } else {
        std::fputs(printed.c_str(), stdout);
    }
    return 0;
}

int runCheck(const std::string& sourcePath, std::string* outString,
             const std::vector<modules::ModuleRoot>& moduleRoots,
             const std::string& importMapPath,
             bool deterministic) {
    if (deterministic) {
        return check::runDeterministicCheckFile(sourcePath, outString, moduleRoots, importMapPath);
    }
    return check::runCheckFile(sourcePath, outString, moduleRoots, importMapPath);
}

int runProveEquivCmd(const std::string& oldPath, const std::string& newPath,
                     const std::string& fnFilter, bool jsonOutput,
                     std::string* outString,
                     const std::vector<modules::ModuleRoot>& moduleRoots,
                     const std::string& importMapPath,
                     bool changedOnly) {
    if (outString) {
        std::ostringstream out, err;
        int rc = check::runProveEquiv(oldPath, newPath, fnFilter, jsonOutput, out, err, moduleRoots, importMapPath,
                                      changedOnly);
        *outString = out.str() + err.str();
        return rc;
    }
    return check::runProveEquiv(oldPath, newPath, fnFilter, jsonOutput, std::cout, std::cerr, moduleRoots, importMapPath,
                                changedOnly);
}

int runSynthTestsCmd(const std::string& inputPath, const std::string& outputPath,
                     bool jsonOutput, std::string* outString,
                     const std::vector<modules::ModuleRoot>& moduleRoots,
                     const std::string& importMapPath) {
    if (outString) {
        std::ostringstream out, err;
        int rc = check::runSynthTests(inputPath, outputPath, jsonOutput, out, err, moduleRoots, importMapPath);
        *outString = out.str() + err.str();
        return rc;
    }
    return check::runSynthTests(inputPath, outputPath, jsonOutput, std::cout, std::cerr, moduleRoots, importMapPath);
}

int runIl(const std::string& sourcePath, std::string* outString,
          const std::string& hostGlobalsPath,
          const std::vector<modules::ModuleRoot>& moduleRoots,
          const std::string& importMapPath,
          const std::string& nativeManifestPath,
          const std::string& nativeLibPath,
          const std::string& feedbackInPath, bool printLowered, bool optStats,
          const IlExtraOptions& extra) {
    // The manifests are read before any compilation happens: an unreadable file
    // or a bad line is a fact about the INVOCATION, and burying it after a
    // long compile would report it as late as possible for no reason.
    std::vector<std::string> hostGlobals;
    if (!hostGlobalsPath.empty()) {
        std::string err;
        if (!loadHostGlobals(hostGlobalsPath, hostGlobals, err)) {
            if (outString) *outString = err;
            else std::fputs(err.c_str(), stderr);
            return 1;
        }
    }
    std::optional<lower::NativeManifest> nativeManifest;
    {
        std::string nativeManifestErr;
        if (!loadNativeManifest(nativeManifestPath, nativeLibPath, nativeManifest, nativeManifestErr)) {
            if (outString) *outString = nativeManifestErr;
            else std::fputs(nativeManifestErr.c_str(), stderr);
            return 1;
        }
    }
    if (nativeManifest) {
        for (const auto& root : nativeManifest->namespaceRoots()) {
            hostGlobals.push_back(root);
        }
    }

    // The graph — resolution, loading, linking — is `src/modules`' job; the
    // CLI is a composition root and stays one. What comes back is the single
    // merged AST module every later stage already understands.
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions moduleOptions{moduleRoots, importMapPath};
    moduleOptions.settings = extra.settings;
    auto astModule = modules::loadProgram(sourcePath, sources, diags, moduleOptions);
    if (!astModule) {
        std::string msg = diags.render(sources);
        if (outString) *outString = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    std::optional<types::InferenceResult> inferred =
        types::inferModule(*astModule, diags, hostGlobals.empty() ? nullptr : &hostGlobals);
    if (diags.hasErrors() || !inferred) {
        std::string msg = diags.render(sources);
        if (outString) *outString = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    // `&sources` is not optional here even though this path only PRINTS the
    // IL: `import.meta` resolves its module's URL out of the source set at
    // lowering time, so a null one would make `bronze il` dump a different
    // program from the one `bronze build` compiles.
    std::optional<spec::TypeProfile> feedbackProfile;
    if (std::string err; !loadFeedbackProfile(feedbackInPath, feedbackProfile, err)) {
        if (outString) *outString = err;
        else std::fputs(err.c_str(), stderr);
        return 1;
    }
    // The ahead-of-time front end, as `bronze build` runs it: the same IL,
    // and so the same IC layout digest a harvest of the build is checked
    // against.
    lower::AheadOfTimeOptions aot;
    aot.hostGlobals = &hostGlobals;
    aot.nativeManifest = nativeManifest ? &*nativeManifest : nullptr;
    aot.selfHostLibrary = selfhost::library();
    auto ilModule = lower::lowerAheadOfTime(*astModule, diags, &*inferred, &sources, aot);
    if (diags.hasErrors() || !ilModule) {
        std::string msg = diags.render(sources);
        if (outString) *outString = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    // The optimised module is the debugging view (what the backend is given);
    // `--lowered` shows lowering's output before the pipeline runs.
    if (!printLowered && !runOptimizer(*ilModule, feedbackProfile, optStats, diags, 0,
                                       extra.reportUnprovenGuards, extra.fnFilter)) {
        std::string msg = diags.render(sources);
        if (outString) *outString = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    reportWarnings(diags, sources);
    inferred = {};
    astModule.reset();
    std::string printed = extra.fnFilter.empty() ? il::print(*ilModule) : il::printFiltered(*ilModule, extra.fnFilter);
    if (outString) {
        *outString = printed;
    } else {
        std::fputs(printed.c_str(), stdout);
    }
    return 0;
}

int runBuild(const std::string& sourcePath, const std::string& outputPath, std::string* errOut,
             bool timings, bool emitObj, const std::string& hostGlobalsPath,
             const std::vector<modules::ModuleRoot>& moduleRoots,
             const std::string& entrySymbol, bool emitShared, bool retainFnSource,
             const std::string& importMapPath,
             const std::string& nativeManifestPath,
             const std::string& nativeLibPath, const std::string& entryResolvesAs,
             const std::string& targetName, bool publishModules, bool emitDebugInfo,
             const std::string& feedbackInPath,
             const std::string& harvestOutPath, size_t buildThreads, bool optStats,
             const BuildExtraOptions& extra) {
    // Two output kinds, named on one command line: a fact about the
    // INVOCATION, so it is refused here, before anything is read or compiled,
    // and it names both flags rather than silently letting one win.
    if (emitObj && emitShared) {
        std::string msg =
            "error: --emit-obj and --emit-shared name two different outputs "
            "(an object for a host's own link step, and a linked loadable module); "
            "pass one\n";
        if (errOut) *errOut = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }
    // The target likewise: an unknown name, or a program (which needs the
    // target's own host binary) for another machine, is refused before any
    // compilation.
    brass::Target target = brass::Target::host();
    brass::object::MachOBuildVersion machoVersion;
    if (!targetName.empty()) {
        std::string targetErr;
        if (!parseTargetName(targetName, target, targetErr, &machoVersion) ||
            ((target != brass::Target::host() || machoVersion.platform != brass::object::macho::PLATFORM_MACOS) &&
             !emitObj && !emitShared)) {
            std::string msg = targetErr.empty()
                ? "error: --target " + targetName + " builds an object or a module for that "
                  "machine (--emit-obj or --emit-shared); a program needs its host binary\n"
                : targetErr;
            if (errOut) *errOut = msg;
            else std::fputs(msg.c_str(), stderr);
            return 1;
        }
    }

    // The backend reports the inside of its own phase, and it is reached
    // through `codegen::Backend`, which no debugging concern belongs in.
    support::setTimingsEnabled(timings);
    PhaseTimer timer(timings);

    // Before any compilation, for the reason runIl gives: a bad manifest is a
    // fact about the invocation.
    std::vector<std::string> hostGlobals;
    if (!hostGlobalsPath.empty()) {
        std::string manifestErr;
        if (!loadHostGlobals(hostGlobalsPath, hostGlobals, manifestErr)) {
            if (errOut) *errOut = manifestErr;
            else std::fputs(manifestErr.c_str(), stderr);
            return 1;
        }
    }
    std::optional<lower::NativeManifest> nativeManifest;
    {
        std::string nativeManifestErr;
        if (!loadNativeManifest(nativeManifestPath, nativeLibPath, nativeManifest, nativeManifestErr)) {
            if (errOut) *errOut = nativeManifestErr;
            else std::fputs(nativeManifestErr.c_str(), stderr);
            return 1;
        }
    }
    if (nativeManifest) {
        for (const auto& root : nativeManifest->namespaceRoots()) {
            hostGlobals.push_back(root);
        }
    }
    // Standalone executables run under `bronze_host`, which always exposes the
    // lazy `Bronze` CLI/OS host namespace (`src/host/cli_sys.cpp`).
    if (!emitObj && !emitShared) {
        bool hasBronze = false;
        for (const auto& g : hostGlobals) {
            if (g == "Bronze") {
                hasBronze = true;
                break;
            }
        }
        if (!hasBronze) hostGlobals.push_back("Bronze");
    }
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions moduleOptions{moduleRoots, importMapPath};
    moduleOptions.entryResolvesAs = entryResolvesAs;
    // The publishing half only. A build has no realm to read, so it cannot
    // know which instances will already exist when the program runs; what it
    // CAN do is leave its own behind, which is what lets a JIT-compiled unit
    // later in the same realm bind them.
    moduleOptions.publishModules = publishModules;
    moduleOptions.settings = extra.settings;

    std::optional<spec::TypeProfile> feedbackProfile;
    if (std::string err; !loadFeedbackProfile(feedbackInPath, feedbackProfile, err)) {
        if (errOut) *errOut = err;
        else std::fputs(err.c_str(), stderr);
        return 1;
    }

    const AotIlCacheInputs cacheInputs{sourcePath, moduleOptions, hostGlobals, nativeManifestPath, nativeLibPath};
    std::optional<il::Module> ilModule;
    if (!extra.planted.empty()) {
        ilModule = lowerChecked(sourcePath, moduleOptions, sources, diags, std::nullopt).il;
        const auto at = check::PlantedAt::read(extra.planted);
        if (ilModule && extra.planted != "none" && (!at || check::plant(*ilModule, *at).kind.empty())) {
            diags.error(Span{}, "no such change to the program: " + extra.planted);
            ilModule.reset();
        }
    } else if (extra.loweredPath.empty() && extra.checkerPath.empty()) {
        ilModule = loadOrLowerAotIl(cacheInputs, nativeManifest ? &*nativeManifest : nullptr, sources, diags, timer);
    } else {
        const std::optional<std::string> given = contentsOf(extra.loweredPath);
        const auto programs = given ? check::importedPrograms(*given) : std::vector<std::string_view>{};
        const bool proved = !extra.checkerPath.empty();
        if (!hostGlobalsPath.empty() || nativeManifest || (!proved && programs.size() != 1)) {
            const std::string msg = !proved && programs.size() != 1 ? "error: '" + extra.loweredPath + "' does not hold one lowered program\n"
                                                                    : "error: --lowered and --proved take a program with no host's globals\n";
            if (errOut) *errOut = msg;
            else std::fputs(msg.c_str(), stderr);
            return 1;
        }
        if (proved) {
            bool simple = false;
            ilModule = lowerProved(extra.checkerPath, sourcePath, moduleOptions, sources, diags, simple).il;
            if (ilModule) std::fprintf(stderr, "proved the same as the source, as %s lowered it\n", simple ? "formal/" : "bronze");
        } else {
            ilModule = lowerChecked(sourcePath, moduleOptions, sources, diags, std::string(programs[0])).il;
        }
    }
    if (!ilModule) {
        std::string msg = diags.render(sources);
        if (errOut) *errOut = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    if (!harvestOutPath.empty()) {
        std::error_code ec;
        const auto abs = std::filesystem::absolute(harvestOutPath, ec);
        ilModule->harvestOutPath = ec ? harvestOutPath : abs.string();
    }

    size_t totalIlInsts = 0;
    for (const il::Function& f : ilModule->functions) {
        for (const il::Block& b : f.blocks) totalIlInsts += b.instructions.size();
    }
    const bool staticFallback = harvestOutPath.empty();
    const bool largeHarvest = !harvestOutPath.empty() && !feedbackProfile && totalIlInsts >= 8000;
    const bool optimized = runOptimizer(*ilModule, feedbackProfile, optStats, diags, buildThreads,
                                        extra.reportUnprovenGuards, extra.fnFilter, staticFallback, largeHarvest);
    feedbackProfile.reset();
    timer.mark("optimize");
    if (!optimized) {
        std::string msg = diags.render(sources);
        if (errOut) *errOut = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }
    reportWarnings(diags, sources);
    // Dropped AFTER lowering rather than never gathered, because the ranges on
    // each function are what lowering produced and the texts are what they
    // index: clearing one place is the whole of the flag, and nothing
    // downstream has to be told about it. The backend emits a blob only for a
    // file it still has. `lineTables` stays: Error.stack's positions come
    // from it, and a build without function source still names the line.
    // And after optimisation: the speculation step checks a harvest against
    // the IC layout digest of the module as lowered, which hashes the texts.
    if (!retainFnSource) ilModule->sourceTexts.clear();

    // `--emit-obj`: same pipeline, stopped after object emission. The output
    // path is used exactly as given — the host's build owns naming and layout
    // — and neither linkExecutable nor the bronze_rt.lib search runs, because
    // linking is the one step that belongs to the HOST's toolchain when the
    // object is destined for embedding.
    codegen::CodegenInspectOptions inspectOpts{extra.fnFilter, extra.dumpMir, extra.dumpLir, extra.dumpAsm,
                                               extra.codegenStats, extra.extractMirPattern, extra.extractMirOutPath};
    if (emitObj) {
        BrassBackend objBackend;
        if (!entrySymbol.empty()) objBackend.setEntrySymbol(entrySymbol);
        objBackend.setHostGlobals(hostGlobals);
        objBackend.setTarget(target);
        objBackend.setMachOBuildVersion(machoVersion);
        objBackend.setEmitDebugInfo(emitDebugInfo);
        objBackend.setDirectJsCalls(true);
        objBackend.setBuildThreads(buildThreads);
        objBackend.setProfileRuntime(extra.profileRuntime);
        objBackend.setInspectOptions(inspectOpts);
        const bool emittedObj = objBackend.emitObject(*ilModule, outputPath, diags);
        timer.mark("codegen");
        timer.total();
        if (!emittedObj) {
            std::string msg = diags.render(sources);
            if (errOut) *errOut = msg;
            else std::fputs(msg.c_str(), stderr);
            return 1;
        }
        if (extra.dumpAsm && !extra.fnFilter.empty()) {
            std::vector<std::string> syms;
            for (const std::string& n : computeUniqueFunctionNames(*ilModule)) {
                if (n.find(extra.fnFilter) != std::string::npos) syms.push_back(n);
            }
            codegen::dumpMatchedAsm(outputPath, syms, stderr);
        }
        return 0;
    }

    // Everything else — an executable, and `--emit-shared`'s loadable module —
    // is the same object, never written as one: it goes straight from the
    // backend to brass's image writer (cli/link.h), which imports the shared
    // runtime and needs no linker on the machine.
    BrassBackend backend;
    if (!entrySymbol.empty()) backend.setEntrySymbol(entrySymbol);
    // Standalone CLI executables run on one main thread in a dedicated process
    // image (`bronze_host`), whereas `--emit-shared` and `--emit-obj` may be
    // loaded by multi-threaded hosts/workers.
    if (!emitShared) backend.setPerThreadModuleData(false);
    backend.setHostGlobals(hostGlobals);
    backend.setTarget(target);
    backend.setEmitDebugInfo(emitDebugInfo);
    backend.setDirectJsCalls(true);
    if (largeHarvest) backend.setOptimize(false);
    backend.setBuildThreads(buildThreads);
    backend.setProfileRuntime(extra.profileRuntime);
    backend.setInspectOptions(inspectOpts);
    std::optional<brass::object::ObjectFile> obj = backend.buildObjectFile(*ilModule, diags);
    ilModule.reset();
    timer.mark("codegen");
    if (!obj) {
        std::string msg = diags.render(sources);
        if (errOut) *errOut = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }

    const bool needDumpAsm = extra.dumpAsm && !extra.fnFilter.empty();
    const bool linked = needDumpAsm
                            ? (emitShared ? linkSharedModule(*obj, outputPath, diags, entrySymbol, machoVersion)
                                          : linkExecutable(*obj, outputPath, diags))
                            : (emitShared ? linkSharedModule(std::move(*obj), outputPath, diags, entrySymbol, machoVersion)
                                          : linkExecutable(std::move(*obj), outputPath, diags));
    timer.mark("link");
    timer.total();

    if (!linked) {
        std::string msg = diags.hasErrors() ? diags.render(sources) : "error: linking failed\n";
        if (errOut) *errOut = msg;
        else std::fputs(msg.c_str(), stderr);
        return 1;
    }
    if (extra.dumpAsm && !extra.fnFilter.empty()) {
        std::vector<std::string> syms;
        for (const auto& f : obj->functions) {
            if (f.name.find(extra.fnFilter) != std::string::npos) syms.push_back(f.name);
        }
        std::string elfPath = emitShared ? outputPath : std::filesystem::path(outputPath).replace_extension(".so").string();
        codegen::dumpMatchedAsm(elfPath, syms, stderr);
    }

    return 0;
}

namespace {
static RunEvalFn s_runEvalFn = nullptr;
static RunFileInJitFn s_runFileInJitFn = nullptr;
}  // namespace

void registerRunHooks(RunEvalFn evalFn, RunFileInJitFn fileFn) {
    s_runEvalFn = evalFn;
    s_runFileInJitFn = fileFn;
}

bool& runExplains() {
    static bool explains = false;
    return explains;
}

static int runEval(std::string_view code, bool emitDebugInfo = false) {
    if (s_runEvalFn) return s_runEvalFn(code, emitDebugInfo);
    return fail("error: eval not supported in this build\n");
}

static int runFileInJit(const std::string& filePath, const std::vector<std::string>& hostGlobals,
                        bool emitDebugInfo, const std::optional<std::string>& classic,
                        const std::vector<std::string>& scriptArgs, bool profileRuntime,
                        const modules::CompileSettings& settings) {
    if (!s_runFileInJitFn) return fail("error: run not supported in this build\n");
    return s_runFileInJitFn(filePath, hostGlobals, emitDebugInfo, classic, scriptArgs, profileRuntime, settings);
}

int runMergeFeedback(int argc, const char* const* argv);

int runDriver(int argc, char** argv) {
    if (argc < 2) return fail(kUsage);
    const std::string command = argv[1];

    // `bronze --help` and `bronze <command> --help` both answer with the usage
    // text, on stdout, exit 0. Every command takes a file path in the position
    // --help lands in, so without this the first thing a new user saw was
    // "error: cannot read --help".
    if (command == "--help" || command == "-h" || command == "help") {
        std::fputs(kUsage, stdout);
        return 0;
    }
    if (argc >= 3) {
        const std::string_view second = argv[2];
        if (second == "--help" || second == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        }
    }

    if (command == "merge-feedback") {
        return runMergeFeedback(argc, argv);
    }

    if (command == "version") {
#if defined(NDEBUG)
        std::puts("bronze 0.1.0 (Release)");
#else
        std::puts("bronze 0.1.0 (Debug)");
#endif
        return 0;
    }

    if (command == "-e" || command == "eval") {
        std::string code;
        bool emitDebugInfo = false;
        for (int i = 2; i < argc; ++i) {
            std::string_view arg = argv[i];
            if (arg == "-g" || arg == "--debug") {
                emitDebugInfo = true;
            } else if (code.empty()) {
                code = argv[i];
            } else {
                return fail("error: unexpected argument " + std::string(arg) + "\n");
            }
        }
        if (code.empty()) return fail("error: missing code to evaluate\n");
        return runEval(code, emitDebugInfo);
    }

    if (command == "run") {
        // The same `--host-globals` manifest `build` takes, so a program an
        // embedding host runs (or the oracle suite's JIT half checks) is
        // lowered against the same provided-globals set both ways.
        std::string sourcePath;
        std::string hostGlobalsPath;
        std::optional<std::string> classic;
        bool emitDebugInfo = false;
        bool profileRuntime = false;
        std::vector<std::string> scriptArgs;
        modules::CompileSettings settings = commandLineSettings();
        std::string flagErr;
        for (int i = 2; i < argc; ++i) {
            std::string_view arg = argv[i];
            if (arg == "--") {
                for (int j = i + 1; j < argc; ++j) scriptArgs.emplace_back(argv[j]);
                break;
            }
            // Before `<file>` only: after it these are the script's.
            if (sourcePath.empty() &&
                takeCompileSetting(std::string(arg), i, argc, argv, settings, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
                continue;
            }
            if (!sourcePath.empty()) {
                // Once `<file>` is named, remaining flags/arguments belong to
                // the script (`Bronze.args`) unless they are bronze run flags.
                if (arg == "-g" || arg == "--debug") {
                    emitDebugInfo = true;
                } else if (arg == "--profile-runtime") {
                    profileRuntime = true;
                } else if (arg == "--classic") {
                    classic = std::string();
                } else if (arg.rfind("--classic=", 0) == 0) {
                    classic = std::string(arg.substr(10));
                } else if (arg == "--host-globals" && i + 1 < argc) {
                    hostGlobalsPath = argv[++i];
                } else {
                    for (int j = i; j < argc; ++j) scriptArgs.emplace_back(argv[j]);
                    break;
                }
                continue;
            }
            if (arg == "-g" || arg == "--debug") {
                emitDebugInfo = true;
            } else if (arg == "--explain") {
                runExplains() = true;
            } else if (arg == "--profile-runtime") {
                profileRuntime = true;
            } else if (arg == "--classic") {
                classic = std::string();
            } else if (arg.rfind("--classic=", 0) == 0) {
                classic = std::string(arg.substr(10));
            } else if (arg == "--host-globals") {
                if (i + 1 < argc) {
                    hostGlobalsPath = argv[++i];
                } else {
                    return fail("error: missing argument for --host-globals\n");
                }
            } else {
                sourcePath = argv[i];
            }
        }
        if (sourcePath.empty()) return fail("error: missing <file>\n");
        std::vector<std::string> hostGlobals;
        if (!hostGlobalsPath.empty()) {
            std::string err;
            if (!loadHostGlobals(hostGlobalsPath, hostGlobals, err)) return fail(err);
        }
        bool hasBronze = false;
        for (const auto& g : hostGlobals) {
            if (g == "Bronze") {
                hasBronze = true;
                break;
            }
        }
        if (!hasBronze) hostGlobals.push_back("Bronze");
        if (classic) settings.commonJsEntry = false;
        return runFileInJit(sourcePath, hostGlobals, emitDebugInfo, classic, scriptArgs, profileRuntime, settings);
    }


    if (command == "lex" || command == "parse") {
        if (argc < 3) return fail("error: missing <file>\n");
        std::string text;
        if (!readFile(argv[2], text)) return fail(std::string("error: cannot read ") + argv[2] + "\n");
        SourceBuffer buffer(argv[2], std::move(text));
        DiagnosticSink diags;
        SourceOptions sourceOptions;
        const bool isJsx = isJsxPath(argv[2]);
        if (isJsx) applyJsxPragmas(buffer.text(), sourceOptions.jsx);
        Lexer lexer(buffer, diags);
        lexer.setJsx(isJsx, Parser::isTypeScriptPath(argv[2]));
        auto tokens = lexer.lex();
        if (diags.hasErrors()) return fail(diags.render(buffer));

        if (command == "lex") {
            for (const auto& t : tokens) {
                std::printf("%s\t%.*s\n", tokenKindName(t.kind),
                            static_cast<int>(t.text.size()), t.text.data());
            }
            return 0;
        }

        Parser parser(std::move(tokens), diags);
        parser.setSourceOptions(sourceOptions, &buffer);
        auto module = parser.parseModule(argv[2]);
        if (diags.hasErrors() || !module) return fail(diags.render(buffer));
        std::fputs(ast::dump(*module).c_str(), stdout);
        return 0;
    }

    if (command == "prove-equiv") return dispatchProveEquivArgs(argc, argv);
    if (command == "verify-lowering") return dispatchVerifyLoweringArgs(argc, argv);
    if (command == "check-source") return dispatchCheckSourceArgs(argc, argv);
    if (command == "synth-tests") return dispatchSynthTestsArgs(argc, argv);
    if (command == "tfb-inspect") return dispatchTfbInspectArgs(argc, argv);
    if (command == "inspect") return dispatchInspectArgs(argc, argv);
    if (command == "optimize") return check::runOptimizeCli(argc, argv);
    if (command == "audit") return check::runAuditCli(argc, argv);

    if (command == "types" || command == "check") {
        if (argc < 3) return fail("error: missing <file>\n");
        std::string sourcePath;
        std::string importMapPath;
        std::vector<modules::ModuleRoot> moduleRoots;
        bool deterministic = false;
        bool fix = false;
        modules::CompileSettings settings = commandLineSettings();
        std::string flagErr;
        for (int i = 2; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--deterministic" && command == "check") {
                deterministic = true;
            } else if (arg == "--fix" && command == "check") {
                fix = true;
            } else if (command == "types" && takeCompileSetting(arg, i, argc, argv, settings, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg == "--module-root") {
                if (i + 1 < argc) {
                    std::string val = argv[++i];
                    size_t eq = val.find('=');
                    if (eq == std::string::npos) return fail("error: --module-root requires <prefix>=<path>\n");
                    moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
                } else {
                    return fail("error: missing argument for --module-root\n");
                }
            } else if (arg.rfind("--module-root=", 0) == 0) {
                std::string val = arg.substr(14);
                size_t eq = val.find('=');
                if (eq == std::string::npos) return fail("error: --module-root requires <prefix>=<path>\n");
                moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
            } else if (arg == "--import-map") {
                if (i + 1 < argc) {
                    importMapPath = argv[++i];
                } else {
                    return fail("error: missing argument for --import-map\n");
                }
            } else if (arg.rfind("--import-map=", 0) == 0) {
                importMapPath = arg.substr(13);
                if (importMapPath.empty()) return fail("error: missing argument for --import-map\n");
            } else if (sourcePath.empty()) {
                sourcePath = arg;
            } else {
                return fail("error: unexpected argument " + arg + "\n");
            }
        }
        if (sourcePath.empty()) return fail("error: missing <file>\n");
        if (fix && deterministic) return fail("error: --fix does not go with --deterministic\n");
        if (fix) return check::runCheckFix(sourcePath, nullptr, moduleRoots, importMapPath);
        if (command == "check") {
            return runCheck(sourcePath, nullptr, moduleRoots, importMapPath, deterministic);
        }
        return runTypes(sourcePath, nullptr, moduleRoots, importMapPath, settings);
    }

    if (command == "il") {
        if (argc < 3) return fail("error: missing <file>\n");
        std::string sourcePath;
        std::string hostGlobalsPath;
        std::string importMapPath;
        std::vector<modules::ModuleRoot> moduleRoots;
        std::string nativeManifestPath;
        std::string feedbackInPath;
        bool printLowered = false;
        bool optStats = false;
        IlExtraOptions ilExtra;
        std::string flagErr;
        ilExtra.settings = commandLineSettings();
        for (int i = 2; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--lowered") {
                printLowered = true;
            } else if (takeCompileSetting(arg, i, argc, argv, ilExtra.settings, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg == "--opt-stats") {
                optStats = true;
            } else if (arg == "--report-unproven-guards") {
                ilExtra.reportUnprovenGuards = true;
            } else if (takeFlagValue(arg, "--fn", i, argc, argv, ilExtra.fnFilter, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg == "--host-globals") {
                if (i + 1 < argc) {
                    hostGlobalsPath = argv[++i];
                } else {
                    return fail("error: missing argument for --host-globals\n");
                }
            } else if (arg == "--native-manifest") {
                if (i + 1 < argc) {
                    nativeManifestPath = argv[++i];
                } else {
                    return fail("error: missing argument for --native-manifest\n");
                }
            } else if (arg.rfind("--native-manifest=", 0) == 0) {
                nativeManifestPath = arg.substr(18);
                if (nativeManifestPath.empty()) return fail("error: missing argument for --native-manifest\n");
            } else if (takeFlagValue(arg, "--feedback-in", i, argc, argv, feedbackInPath, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg == "--module-root") {
                if (i + 1 < argc) {
                    std::string val = argv[++i];
                    size_t eq = val.find('=');
                    if (eq == std::string::npos) return fail("error: --module-root requires <prefix>=<path>\n");
                    moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
                } else {
                    return fail("error: missing argument for --module-root\n");
                }
            } else if (arg.rfind("--module-root=", 0) == 0) {
                std::string val = arg.substr(14);
                size_t eq = val.find('=');
                if (eq == std::string::npos) return fail("error: --module-root requires <prefix>=<path>\n");
                moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
            } else if (arg == "--import-map") {
                if (i + 1 < argc) {
                    importMapPath = argv[++i];
                } else {
                    return fail("error: missing argument for --import-map\n");
                }
            } else if (arg.rfind("--import-map=", 0) == 0) {
                importMapPath = arg.substr(13);
                if (importMapPath.empty()) return fail("error: missing argument for --import-map\n");
            } else if (sourcePath.empty()) {
                sourcePath = arg;
            } else {
                return fail("error: unexpected argument " + arg + "\n");
            }
        }
        if (sourcePath.empty()) return fail("error: missing <file>\n");
        if (printLowered && (!feedbackInPath.empty() || optStats)) {
            return fail("error: --lowered prints the IL before optimisation, which reads no "
                        "--feedback-in and has no --opt-stats\n");
        }
        return runIl(sourcePath, nullptr, hostGlobalsPath, moduleRoots, importMapPath,
                     nativeManifestPath, {}, feedbackInPath,
                     printLowered, optStats, ilExtra);
    }

    if (command == "build") {
        if (argc < 3) return fail("error: missing <file>\n");
        std::string sourcePath;
        std::string outputPath = "a.exe";
        std::string hostGlobalsPath;
        std::string entrySymbol;
        std::string importMapPath;
        std::vector<modules::ModuleRoot> moduleRoots;
        bool timings = false;
        bool emitObj = false;
        bool emitShared = false;
        bool retainFnSource = true;
        std::string nativeManifestPath;
        std::string targetName;
        bool emitDebugInfo = false;
        bool publishModules = false;
        bool optStats = false;
        std::string feedbackInPath;
        std::string harvestOutPath;
        std::string jobsText;
        std::string flagErr;
        BuildExtraOptions buildExtra;
        buildExtra.settings = commandLineSettings();

        for (int i = 2; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "-g" || arg == "--debug") {
                emitDebugInfo = true;
            } else if (takeCompileSetting(arg, i, argc, argv, buildExtra.settings, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg == "--dump-mir") {
                buildExtra.dumpMir = true;
            } else if (arg == "--dump-lir") {
                buildExtra.dumpLir = true;
            } else if (arg == "--dump-asm") {
                buildExtra.dumpAsm = true;
            } else if (arg == "--codegen-stats") {
                buildExtra.codegenStats = true;
            } else if (arg == "--report-unproven-guards") {
                buildExtra.reportUnprovenGuards = true;
            } else if (arg == "--profile-runtime") {
                buildExtra.profileRuntime = true;
            } else if (takeFlagValue(arg, "--fn", i, argc, argv, buildExtra.fnFilter, flagErr) ||
                       takeFlagValue(arg, "--lowered", i, argc, argv, buildExtra.loweredPath, flagErr) ||
                       takeFlagValue(arg, "--proved", i, argc, argv, buildExtra.checkerPath, flagErr) ||
                       takeFlagValue(arg, "--planted", i, argc, argv, buildExtra.planted, flagErr) ||
                       takeFlagValue(arg, "--extract-mir", i, argc, argv, buildExtra.extractMirPattern, flagErr) ||
                       takeFlagValue(arg, "--extract-mir-out", i, argc, argv, buildExtra.extractMirOutPath, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg == "--target") {
                if (i + 1 < argc) {
                    targetName = argv[++i];
                } else {
                    return fail("error: missing argument for --target\n");
                }
            } else if (arg.rfind("--target=", 0) == 0) {
                targetName = arg.substr(9);
                if (targetName.empty()) return fail("error: missing argument for --target\n");
            } else if (arg == "--no-fn-source") {
                retainFnSource = false;
            } else if (arg == "--timings") {
                timings = true;
            } else if (arg == "--size-report") {
                codegen::setSizeReportEnabled(true);
            } else if (arg == "--opt-stats") {
                optStats = true;
            } else if (arg == "--emit-obj") {
                emitObj = true;
            } else if (arg == "--emit-shared") {
                emitShared = true;
            } else if (arg == "--module-registry") {
                publishModules = true;
            } else if (arg == "--entry-symbol") {
                if (i + 1 < argc) {
                    entrySymbol = argv[++i];
                } else {
                    return fail("error: missing argument for --entry-symbol\n");
                }
            } else if (arg.rfind("--entry-symbol=", 0) == 0) {
                entrySymbol = arg.substr(15);
                if (entrySymbol.empty()) {
                    return fail("error: missing argument for --entry-symbol\n");
                }
            } else if (arg == "--host-globals") {
                if (i + 1 < argc) {
                    hostGlobalsPath = argv[++i];
                } else {
                    return fail("error: missing argument for --host-globals\n");
                }
            } else if (arg == "--native-manifest") {
                if (i + 1 < argc) {
                    nativeManifestPath = argv[++i];
                } else {
                    return fail("error: missing argument for --native-manifest\n");
                }
            } else if (arg.rfind("--native-manifest=", 0) == 0) {
                nativeManifestPath = arg.substr(18);
                if (nativeManifestPath.empty()) return fail("error: missing argument for --native-manifest\n");
            } else if (takeFlagValue(arg, "--feedback-in", i, argc, argv, feedbackInPath, flagErr) ||
                       takeFlagValue(arg, "--harvest-out", i, argc, argv, harvestOutPath, flagErr) ||
                       takeFlagValue(arg, "--jobs", i, argc, argv, jobsText, flagErr) ||
                       takeFlagValue(arg, "-j", i, argc, argv, jobsText, flagErr)) {
                if (!flagErr.empty()) return fail(flagErr);
            } else if (arg.size() > 2 && arg.compare(0, 2, "-j") == 0) {
                jobsText = arg.substr(2);
            } else if (arg == "--module-root") {
                if (i + 1 < argc) {
                    std::string val = argv[++i];
                    size_t eq = val.find('=');
                    if (eq == std::string::npos) return fail("error: --module-root requires <prefix>=<path>\n");
                    moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
                } else {
                    return fail("error: missing argument for --module-root\n");
                }
            } else if (arg.rfind("--module-root=", 0) == 0) {
                std::string val = arg.substr(14);
                size_t eq = val.find('=');
                if (eq == std::string::npos) return fail("error: --module-root requires <prefix>=<path>\n");
                moduleRoots.push_back({val.substr(0, eq), val.substr(eq + 1)});
            } else if (arg == "--import-map") {
                if (i + 1 < argc) {
                    importMapPath = argv[++i];
                } else {
                    return fail("error: missing argument for --import-map\n");
                }
            } else if (arg.rfind("--import-map=", 0) == 0) {
                importMapPath = arg.substr(13);
                if (importMapPath.empty()) return fail("error: missing argument for --import-map\n");
            } else if (arg == "-o") {
                if (i + 1 < argc) {
                    outputPath = argv[++i];
                } else {
                    return fail("error: missing argument for -o\n");
                }
            } else if (sourcePath.empty()) {
                sourcePath = arg;
            } else {
                return fail("error: unexpected argument " + arg + "\n");
            }
        }

        if (sourcePath.empty()) return fail("error: missing <file>\n");
        size_t buildThreads = 0;
        if (!jobsText.empty()) {
            char* end = nullptr;
            const unsigned long n = std::strtoul(jobsText.c_str(), &end, 10);
            if (!end || *end != '\0' || n == 0) {
                return fail("error: -j/--jobs takes a thread count of at least 1, not '" + jobsText + "'\n");
            }
            buildThreads = static_cast<size_t>(n);
        }
        return runBuild(sourcePath, outputPath, nullptr, timings, emitObj,
                        hostGlobalsPath, moduleRoots, entrySymbol,
                        emitShared, retainFnSource, importMapPath,
                        nativeManifestPath, {}, {},
                        targetName, publishModules, emitDebugInfo,
                        feedbackInPath, harvestOutPath, buildThreads, optStats, buildExtra);
    }

    return fail(kUsage);
}

}  // namespace bronze::cli
