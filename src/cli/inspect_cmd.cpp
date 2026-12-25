#include "cli/inspect_cmd.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "cli/driver.h"
#include "cli/driver_helpers.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/codegen_report.h"
#include "il/il.h"
#include "il/print.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "opt/pipeline/pipeline.h"
#include "selfhost/selfhost_library.h"
#include "support/diagnostics.h"
#include "types/infer.h"

namespace bronze::cli {

int dispatchInspectArgs(int argc, char** argv) {
    std::string sourcePath;
    std::string fnFilter;
    std::string feedbackInPath;
    std::string extractMirPath;
    bool showIl = false;
    bool showMir = false;
    bool showLir = false;
    bool showAsm = false;
    bool showGuards = false;
    bool codegenStats = false;
    bool anyExplicit = false;
    std::string flagErr;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--il") {
            showIl = anyExplicit = true;
        } else if (arg == "--mir") {
            showMir = anyExplicit = true;
        } else if (arg == "--lir") {
            showLir = anyExplicit = true;
        } else if (arg == "--asm") {
            showAsm = anyExplicit = true;
        } else if (arg == "--unproven-guards" || arg == "--report-unproven-guards") {
            showGuards = anyExplicit = true;
        } else if (arg == "--codegen-stats") {
            codegenStats = anyExplicit = true;
        } else if (takeFlagValue(arg, "--fn", i, argc, argv, fnFilter, flagErr) ||
                   takeFlagValue(arg, "--feedback-in", i, argc, argv, feedbackInPath, flagErr) ||
                   takeFlagValue(arg, "--extract-mir", i, argc, argv, extractMirPath, flagErr)) {
            if (!flagErr.empty()) return fail(flagErr);
        } else if (sourcePath.empty() && !arg.starts_with("-")) {
            sourcePath = arg;
        } else {
            return fail("error: unexpected argument '" + arg + "' for inspect\n");
        }
    }
    if (sourcePath.empty() || (fnFilter.empty() && !codegenStats && !showGuards)) {
        return fail("usage: bronze inspect <file.js> --fn <pattern> [--feedback-in <file.tfb>] "
                    "[--il] [--mir] [--lir] [--asm] [--unproven-guards] [--codegen-stats] "
                    "[--extract-mir <out.mir>]\n");
    }
    if (!anyExplicit) {
        showIl = showMir = showLir = showAsm = showGuards = true;
    }

    std::optional<spec::TypeProfile> feedback;
    if (std::string err; !loadFeedbackProfile(feedbackInPath, feedback, err)) return fail(err);

    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions moduleOptions;
    moduleOptions.settings = commandLineSettings();
    auto astMod = modules::loadProgram(sourcePath, sources, diags, moduleOptions);
    if (!astMod) return fail(diags.render(sources));

    auto inferred = types::inferModule(*astMod, diags, nullptr);
    if (diags.hasErrors() || !inferred) return fail(diags.render(sources));

    lower::AheadOfTimeOptions aot;
    aot.selfHostLibrary = selfhost::library();
    auto ilMod = lower::lowerAheadOfTime(*astMod, diags, &*inferred, &sources, aot);
    if (diags.hasErrors() || !ilMod) return fail(diags.render(sources));
    inferred.reset();
    astMod.reset();

    opt::OptimizeOptions optOpts;
    optOpts.diags = &diags;
    optOpts.speculate.staticFallback = !feedback.has_value();
    optOpts.reportUnprovenGuards = showGuards;
    optOpts.reportFnFilter = fnFilter;
    const opt::OptimizeResult optRes = opt::optimizeModule(*ilMod, feedback ? &*feedback : nullptr, optOpts);
    if (!optRes.ok) return fail(diags.render(sources));

    if (showIl) {
        const std::vector<std::string> uNames = computeUniqueFunctionNames(*ilMod);
        std::fprintf(stdout, "=== IL (%s) ===\n%s\n", fnFilter.empty() ? "all" : fnFilter.c_str(),
                     il::printFiltered(*ilMod, fnFilter, uNames).c_str());
    }
    if (showGuards && !optRes.unprovenGuardsReport.empty()) {
        std::fputs(optRes.unprovenGuardsReport.c_str(), stdout);
    }

    if (showMir || showLir || showAsm || codegenStats || !extractMirPath.empty()) {
        BrassBackend backend;
        backend.setDirectJsCalls(true);
        codegen::CodegenInspectOptions copts;
        copts.fnFilter = fnFilter;
        copts.dumpMir = showMir;
        copts.dumpLir = showLir;
        copts.dumpAsm = showAsm;
        copts.codegenStats = codegenStats;
        if (!extractMirPath.empty()) {
            copts.extractMirPattern = fnFilter;
            copts.extractMirOutPath = extractMirPath;
        }
        backend.setInspectOptions(std::move(copts));

        if (showAsm) {
            std::filesystem::path tmpObj = std::filesystem::temp_directory_path() / "bronze_inspect_tmp.o";
#if !defined(_WIN32)
            tmpObj = std::filesystem::temp_directory_path() /
                     ("bronze_inspect_" + std::to_string(static_cast<unsigned long>(::getpid())) + ".o");
#endif
            const bool ok = backend.emitObject(*ilMod, tmpObj.string(), diags);
            if (!ok) {
                std::error_code ec;
                std::filesystem::remove(tmpObj, ec);
                return fail(diags.render(sources));
            }
            const std::vector<std::string> uNames = computeUniqueFunctionNames(*ilMod);
            std::vector<std::string> syms;
            for (const std::string& n : uNames) {
                if (fnFilter.empty() || n.find(fnFilter) != std::string::npos) syms.push_back(n);
            }
            codegen::dumpMatchedAsm(tmpObj.string(), syms, stdout);
            std::error_code ec;
            std::filesystem::remove(tmpObj, ec);
        } else {
            auto obj = backend.buildObjectFile(*ilMod, diags);
            if (!obj) return fail(diags.render(sources));
        }
    }
    return 0;
}

}  // namespace bronze::cli
