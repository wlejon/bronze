// Scripts compiled ahead of time to loadable modules (eval.h, "Ahead-of-time
// modules"): built through the evaluator's own front end, written by brass's
// image writer, checked against their record before they run.

#include "eval/eval.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <brass/gc/native_frames.hpp>
#include <brass/interpreter/interpreter.hpp>
#include <brass/runtime/exception.hpp>

#include "abi/bronze_abi.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/brass_backend_sections.h"
#include "codegen-brass/cold_companion.h"
#include "codegen-brass/module_image.h"
#include "embed/embed.h"
#include "embed/embed_debug.h"
#include "embed/embed_native.h"
#include "eval/code_cache.h"
#include "eval/eval_internal.h"
#include "modules/modules.h"
#include "opt/pipeline/pipeline.h"
#include "runtime/cold_resolve.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/host_fast_registry.h"
#include "runtime/rt_state.h"
#include "runtime/sampler.h"
#include "support/diagnostics.h"
#include "support/source.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace bronze::eval {

namespace fs = std::filesystem;

namespace {

// An image's interpreted cold functions are built by the code generator,
// which every process that loads an image links through eval
// (codegen-brass/cold_companion.h).
[[maybe_unused]] const bool g_coldResolverInstalled = [] {
    runtime::setColdResolver([](const void* link, uint32_t cell) {
        codegen::resolveColdCell(static_cast<const codegen::ColdLink*>(link), cell);
    });
    return true;
}();

// The entry every module is built under. Not the default `bronze_main`, whose
// stamp keeps a historical spelling (bronze_object_abi_fingerprint): a module
// here is one of several units a host loads, and each is looked up in its own
// image, so one name serves them all.
constexpr const char* kEntrySymbol = "bronze_unit";

// The text a failed compile renders, for a host's log.
std::string rendered(DiagnosticSink& diags, const SourceSet& sources, const char* fallback) {
    std::string msg = diags.render(sources);
    return msg.empty() ? std::string(fallback) : msg;
}

}  // namespace

namespace detail {

void* openModuleImage(const fs::path& path, std::string& error) {
#ifdef _WIN32
    std::error_code ec;
    const fs::path abs = fs::absolute(path, ec);
    DWORD prevMode = 0;
    const BOOL modeSet = ::SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &prevMode);
    HMODULE h = ::LoadLibraryExW((ec ? path : abs).wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const DWORD err = h ? 0 : ::GetLastError();
    if (modeSet) {
        ::SetThreadErrorMode(prevMode, nullptr);
    }
    if (!h) {
        error = "Windows error " + std::to_string(static_cast<unsigned long>(err));
        return nullptr;
    }
    return reinterpret_cast<void*>(h);
#else
    void* h = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        const char* msg = ::dlerror();
        error = msg ? msg : "dlopen failed";
    }
    return h;
#endif
}

void* moduleImageSymbol(void* image, const std::string& name) {
#ifdef _WIN32
    return reinterpret_cast<void*>(::GetProcAddress(reinterpret_cast<HMODULE>(image), name.c_str()));
#else
    return ::dlsym(image, name.c_str());
#endif
}

void closeModuleImage(void* image) {
#ifdef _WIN32
    ::FreeLibrary(reinterpret_cast<HMODULE>(image));
#else
    ::dlclose(image);
#endif
}

}  // namespace detail

namespace {

void* openImage(const fs::path& path, std::string& error) { return detail::openModuleImage(path, error); }
void* imageSymbol(void* image, const std::string& name) { return detail::moduleImageSymbol(image, name); }
void closeImage(void* image) { detail::closeModuleImage(image); }

// The entry called for its value, as the tiered engine's run() returns one: a
// module with top-level await answers its promise. A throw an interpreted
// frame made (code the module reached through eval) arrives as brass's
// interpreter exception and continues as the runtime's one exception kind.
uint64_t callEntry(void* entry) {
    uint64_t thrown = 0;
    try {
        brass::GeneratedCodeEntryScope scope;
        return reinterpret_cast<uint64_t (*)()>(entry)();
    } catch (const brass::InterpreterThrownException& e) {
        thrown = e.value().raw_bits();
    }
    throw brass::runtime::BrassException(brass::HostValue::from_raw(thrown));
}

}  // namespace

ModuleBuildResult buildModule(std::string_view source, const EvalOptions& options, const std::string& modulePath,
                              const std::string& recordPath) {
    ModuleBuildResult out;
    SourceSet sources;
    DiagnosticSink diags;
    detail::CompileInputs in;
    if (!detail::gatherInputs(options, in, diags)) {
        out.errorMessage = rendered(diags, sources, "the compile's inputs could not be read");
        return out;
    }
    modules::ModuleOptions modOpts = detail::moduleOptionsFor(options);
    modules::DependencyLog deps;
    modOpts.dependencyLog = &deps;
    std::vector<cache::KeyPart> keyParts;
    const cache::Digest profiledKey =
        detail::programKey(cache::moduleKeyMaterial(), options, modOpts, in, source, true, &keyParts);
    // As a rebuild with the same inputs writes the same module.
    const std::string resName = detail::moduleResName(options, modOpts, in, source);

    auto astModule = modules::loadProgramSource(std::string(source), options.filename, sources, diags, modOpts);
    if (diags.hasErrors() || !astModule) {
        out.errorMessage = rendered(diags, sources, "the module graph could not be loaded");
        return out;
    }
    std::unique_ptr<il::Module> ilModule = detail::lowerProgram(*astModule, options, in, resName, diags, sources,
                                                                    /*aheadOfTime=*/true);
    if (!ilModule) {
        out.errorMessage = rendered(diags, sources, "lowering failed");
        return out;
    }
    // The optimiser pipeline, as `bronze build` runs it: the profile or
    // harvest (EvalOptions::feedbackInPath) is applied when it is this
    // module's (OptimizeResult::profileFits), which is what `feedbackApplied`
    // reports.
    {
        opt::OptimizeOptions optOptions;
        optOptions.diags = &diags;
        optOptions.threads = options.buildThreads;
        optOptions.speculate.staticFallback = true;
        optOptions.speculate.hostFastLookup = &runtime::rtLookupHostFastDesc;
        const opt::OptimizeResult optimized =
            opt::optimizeModule(*ilModule, in.feedback ? &*in.feedback : nullptr, optOptions);
        if (!optimized.ok) {
            out.errorMessage = rendered(diags, sources, "the IL failed verification");
            return out;
        }
        out.feedbackApplied = optimized.profileFits();
    }
    // A profile that is not this module's (another build's harvest: the text,
    // the options or the compiler changed since) stops the build here, before
    // code generation: the host is after the module built on a run of this
    // program, and a module built on nothing is not that.
    if (!out.feedbackApplied && !options.feedbackInPath.empty()) {
        out.profileStale = true;
        out.errorMessage = "the profile " + options.feedbackInPath + " is not this program's";
        return out;
    }
    for (const il::Function& fn : ilModule->functions) {
        if (fn.isExternal || fn.blocks.empty()) continue;
        ++out.functions;
        if (fn.heat == il::Function::Heat::Never || fn.heat == il::Function::Heat::Entered) ++out.coldFunctions;
    }
    // After the pipeline: the speculation step checks a harvest against the
    // IC layout digest of the module as lowered, which hashes the texts.
    if (!options.retainSource) ilModule->sourceTexts.clear();

    BrassBackend backend;
    backend.setEntrySymbol(kEntrySymbol);
    backend.setHostGlobals(in.hostGlobals);
    backend.setEmitDebugInfo(options.emitDebugInfo);
    // An image is closed only before any of its code has run (closeImage).
    backend.setDirectJsCalls(true);
    backend.setBuildThreads(options.buildThreads);
    // A module's host harvests it into a profile and builds it again on that
    // (EvalOptions::harvestOutPath at its run): the evidence a harvest build
    // keeps, so that rebuild has what `bronze build --harvest-out` gives one.
    backend.setHarvestEvidence(true);
    std::optional<brass::object::ObjectFile> obj = backend.buildObjectFile(*ilModule, diags);
    if (!obj) {
        out.errorMessage = rendered(diags, sources, "code generation failed");
        return out;
    }
    // No search path but the module's own directory: a module is only ever
    // mapped into a process already running the shared runtime, whose loaded
    // copy satisfies the import by name, and a build machine's path written
    // into the image would mean nothing on another.
    if (!codegen::writeModuleImage(std::move(*obj), modulePath, diags, kEntrySymbol, {}, {})) {
        out.errorMessage = rendered(diags, sources, "the module could not be written");
        return out;
    }
#ifdef __APPLE__
    // macOS checks a newly written executable image the first time any
    // process maps it, and remembers the answer for the file: 1.5 s for
    // smallworlds' 250 MB module, 3 ms on every later open. Opened once here
    // (the build runs off the page, an installed app's in the background),
    // so the launch that loads it does not pay that on its page thread. None
    // of its code runs; a module that cannot be opened in this process (no
    // runtime here to bind it against) is simply not warmed.
    {
        std::string ignored;
        if (void* warm = openImage(fs::path(modulePath), ignored)) closeImage(warm);
    }
#endif

    cache::ModuleRecord record{resName, kEntrySymbol, fs::path(modulePath).filename().string()};
    std::string err;
    if (!cache::writeModuleRecord(fs::path(recordPath), profiledKey, keyParts, record, sources, deps, err)) {
        out.errorMessage = err;
        return out;
    }
    out.filesRead = deps.filesRead;
    out.success = true;
    return out;
}

LoadedModule loadModule(std::string_view source, const EvalOptions& options, const std::string& recordPath) {
    LoadedModule out;
    if (embed::debug::attached()) {
        out.why = "a debugger is attached, and a module built ahead of time cannot be debugged";
        return out;
    }
    DiagnosticSink diags;
    detail::CompileInputs in;
    if (!detail::gatherInputs(options, in, diags, /*keyOnly=*/true)) {
        out.why = rendered(diags, SourceSet{}, "the compile's inputs could not be read");
        return out;
    }
    const modules::ModuleOptions modOpts = detail::moduleOptionsFor(options);
    std::vector<cache::KeyPart> keyParts;
    const cache::Digest key =
        detail::programKey(cache::moduleKeyMaterial(), options, modOpts, in, source, true, &keyParts);
    cache::ModuleRecord record;
    if (!cache::readModuleRecord(fs::path(recordPath), key, keyParts, source, modOpts.moduleRoots, record,
                                 out.why)) {
        return out;
    }

    const fs::path modulePath = fs::path(recordPath).parent_path() / record.moduleFile;
    out.modulePath = modulePath.string();
    std::string error;
    void* image = openImage(modulePath, error);
    if (!image) {
        out.why = "the module could not be loaded (" + error + ")";
        return out;
    }
    // The stamp before anything else is looked up: nothing from an image of
    // unknown vintage runs, and the record's own ABI check is about the file
    // beside it, which may have been replaced.
    const auto* stamp = static_cast<const uint32_t*>(imageSymbol(image, record.entrySymbol + "_abi_fingerprint"));
    if (!stamp || *stamp != BRONZE_ABI_FINGERPRINT) {
        out.why = stamp ? "the module was compiled against another bronze ABI" : "the module carries no ABI stamp";
        closeImage(image);
        return out;
    }
    void* entry = imageSymbol(image, record.entrySymbol);
    if (!entry) {
        out.why = "the module exports no " + record.entrySymbol;
        closeImage(image);
        return out;
    }
    // Validate the import table read-only against this thread's registry so a
    // missing native fails cleanly before entry without mutating the shared
    // home `.data` slots (`bronze_unit` prologue binds `table + delta` per thread).
    if (void* table = imageSymbol(image, record.entrySymbol + "_native_imports")) {
        out.nativeImportsTable = table;
        if (!in.deferNativeBind) {
            std::vector<std::string> missing;
            if (!embed::checkNativeImports(table, &missing)) {
                out.why = "the host registers no native for";
                for (const auto& m : missing) out.why += " " + m;
                closeImage(image);
                return out;
            }
        }
    }
    out.resName = record.resName;
    out.entry = entry;
    out.icIdentity = imageSymbol(image, record.entrySymbol + "_ic_identity");
    out.moduleSlotCell = static_cast<const uint64_t*>(
        imageSymbol(image, codegen::moduleSymbolName(record.entrySymbol, "__bronze_module_slot")));
    if (const auto* cold = static_cast<const uint64_t*>(imageSymbol(image, codegen::coldEntriesSymbol(record.entrySymbol)))) {
        out.coldEntryCount = static_cast<uint32_t>(cold[0]);
        out.coldEntries = cold + 1;
    }
    out.ok = true;
    return out;
}

embed::CallResult runModule(const LoadedModule& module, const EvalOptions& options) {
    bronze::ShadowStackFrame rootFrame;
    if (!module.ok || !module.entry) {
        Value err;
        const std::string msg = "module not loaded: " + (module.why.empty() ? std::string("no entry") : module.why);
        runtime::rtTryCatch([&] { runtime::rtThrowSyntaxError(msg); }, err);
        return embed::CallResult{err, /*thrown=*/true};
    }
    // The thread that runs a module's entry runs its compiled code from then
    // on: what the sampling profiler needs to know (embed's runEntry says so too).
    runtime::samplerNoteJsThread();
    // Before the entry, whose init registers the caches the harvest reads.
    if (!options.harvestOutPath.empty()) embed::harvestInlineCaches(module.icIdentity, options.harvestOutPath);

    uint64_t epoch = 0;
    if (options.moduleHandleOut) {
        epoch = embed::beginModuleLoad();
        *options.moduleHandleOut = epoch;
    } else if (options.moduleHandle) {
        epoch = options.moduleHandle;
        runtime::rtResumeModuleEpoch(epoch);
    }
    // Held across the drain, which may collect: a module with top-level await
    // returns its promise, and the drain runs the rest of that module.
    Value entryOut = Value::fromUndefined();
    bool threw = false;
    {
        bronze::ShadowStackFrame stackFrame;
        threw = runtime::rtTryCatch([&] { entryOut = Value(callEntry(module.entry)); }, entryOut);
    }
    embed::Persistent entryVal{entryOut};
    if (!threw && embed::isPromise(entryVal.get())) {
        entryVal.set(detail::endOfAsyncProgram(entryVal.get(), module.resName, options));
    }
    if (!options.madeByImport) embed::drainMicrotasks();
    if (epoch != 0) embed::endModuleLoad(epoch);

    if (threw) return embed::CallResult{entryVal.get(), /*thrown=*/true};
    if (entryVal.get().isObject() && embed::isPromise(entryVal.get())) {
        return embed::CallResult{entryVal.get(), /*thrown=*/false};
    }
    embed::GlobalValue g = embed::globalValue(module.resName);
    embed::Persistent result{g.found ? g.value : embed::undefined()};
    embed::GlobalValue glob = embed::globalValue("globalThis");
    if (glob.found) embed::deleteProperty(glob.value, module.resName);
    return embed::CallResult{result.get(), /*thrown=*/false};
}

bool mergeFeedbackProfiles(const std::string& priorPath, const std::string& currentPath, const std::string& outPath) {
    std::string err;
    std::optional<spec::TypeProfile> prior = spec::TypeProfile::load(priorPath, &err);
    std::optional<spec::TypeProfile> curr = spec::TypeProfile::load(currentPath, &err);
    if (!prior || !curr || prior->harvest() == nullptr || curr->harvest() == nullptr) return false;
    spec::Harvest merged = *prior->harvest();
    if (!merged.merge(*curr->harvest())) return false;
    spec::TypeProfile out;
    out.setHarvest(std::move(merged));
    const std::string text = out.serialize();
    const std::string tmpPath = outPath + ".merge.tmp";
    {
        std::ofstream f(tmpPath, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f) return false;
    }
    std::error_code ec;
    std::filesystem::rename(tmpPath, outPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

}  // namespace bronze::eval
