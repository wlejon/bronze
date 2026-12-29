#include "cli/run.h"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <string>

#include "cli/explain.h"
#include "cli/source_lines.h"
#include "eval/eval.h"
#include "embed/embed.h"
#include "embed/embed_debug.h"
#include "host/cli_sys.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/microtask.h"
#include "runtime/module_registry.h"
#include "runtime/runtime_profile_umbrella.h"
#include "runtime/sampler.h"

namespace bronze::cli {

namespace {

// The number after the last colon of `text`, which is cut off with it; 0 when
// there is none.
uint32_t takeNumber(std::string& text) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon + 1 == text.size() || text.size() - colon > 10 ||
        text.find_first_not_of("0123456789", colon + 1) != std::string::npos) {
        return 0;
    }
    const auto n = static_cast<uint32_t>(std::strtoul(text.c_str() + colon + 1, nullptr, 10));
    text.resize(colon);
    return n;
}

// The source line of the first frame in a report's stack that has one. `code`
// is the text of `<eval>`.
std::string excerptOfStack(const std::string& report, std::string_view code) {
    std::istringstream lines(report);
    for (std::string l; std::getline(lines, l);) {
        if (l.rfind("    at ", 0) != 0) continue;
        std::string place = l.substr(7);
        if (!place.empty() && place.back() == ')') {
            const size_t open = place.find(" (");
            if (open == std::string::npos) continue;
            place = place.substr(open + 2, place.size() - open - 3);
        }
        const uint32_t column = takeNumber(place);
        const uint32_t line = column == 0 ? 0 : takeNumber(place);
        if (line == 0) continue;
        SourceLines source;
        const std::string text =
            source.line(place, line, [&] { return place == "<eval>" ? std::string(code) : std::string(); });
        return text.empty() ? std::string() : excerpt(text, line, column, "  ");
    }
    return {};
}

// The report a built program makes when its top level throws
// (rtRunModuleEntry): an Error with its stack, anything else inspected. Below
// it, the line it was thrown at, or `explained` when there is that.
int reportUncaught(Value thrown, std::string_view code = {}, const std::string& explained = {}) {
    const std::string text = runtime::rtUncaughtReport(thrown);
    const std::string more = explained.empty() ? excerptOfStack(text, code) : explained;
    std::fflush(stdout);
    std::fprintf(stderr, "%s\n%s%s", text.c_str(), more.empty() ? "" : "\n", more.c_str());
    return 1;
}

}  // namespace

int runEvalReal(std::string_view code, bool emitDebugInfo) {
    embed::setupIo();
    bronze::ShadowStackFrame rootFrame;
    eval::installDefaultDynamicHooks();
    host::installCliHost({{}, host::ownExecutablePath(), &eval::stopBackgroundCompiles});
    embed::CallResult res = eval::evalScript(
        code,
        eval::EvalOptions{.filename = "<eval>", .livesForProcess = true, .emitDebugInfo = emitDebugInfo});
    eval::stopBackgroundCompiles();
    if (res.thrown) return reportUncaught(res.value, code);
    if (!res.value.isUndefined()) {
        std::string out = embed::toUtf8(res.value);
        std::printf("%s\n", out.c_str());
    }
    return runtime::rtRejectionReported() ? 1 : 0;
}

int runFileInJitReal(const std::string& filePath, const std::vector<std::string>& hostGlobals,
                     bool emitDebugInfo, const std::optional<std::string>& classic,
                     const std::vector<std::string>& scriptArgs, bool profileRuntime,
                     const modules::CompileSettings& settings) {
    embed::setupIo();
    if (profileRuntime) runtime::enableRuntimeProfile();
    // This thread runs the program's JIT-compiled JS: the same note the
    // standalone main and the embed entry make, so BRONZE_SAMPLE=1 profiles
    // a `bronze run` exactly as it profiles a built program. A no-op unless
    // the sampler is armed.
    runtime::samplerNoteJsThread();
    std::optional<Explainer> explainer;
    if (runExplains()) {
        explainer.emplace();
        embed::debug::attach(&*explainer);
        embed::debug::setExceptionMode(embed::debug::ExceptionMode::All);
    }
    bronze::ShadowStackFrame rootFrame;
    eval::installDefaultDynamicHooks();
    host::installCliHost({scriptArgs, host::ownExecutablePath(), &eval::stopBackgroundCompiles});
    embed::CallResult res = eval::evalFile(
        filePath, eval::EvalOptions{.filename = filePath,
                          .hostGlobals = hostGlobals,
                          .classicScript = classic.has_value(),
                          .classicScriptMarker = classic.value_or(std::string()),
                          // A program run from the command line is a Script:
                          // what it declares is on the global object when it
                          // has run (`--classic` instantiates it properly).
                          .publishTopLevel = !classic.has_value(),
                          .livesForProcess = true,
                          .emitDebugInfo = emitDebugInfo,
                          .moduleRegistry = true,
                          .publishEntry = true,
                          .importsAtRun = true,
                          .settings = settings});
    eval::stopBackgroundCompiles();
    std::string explained;
    if (explainer) {
        if (res.thrown) explained = explainer->of(res.value);
        embed::debug::detach();
    }
    if (res.thrown) return reportUncaught(res.value, {}, explained);
    if (runtime::rtRejectionReported()) return 1;
    // Nothing is left to run, and a module of the program still waits: what it
    // imports waits for it.
    if (const std::vector<std::string> waiting = runtime::rtModuleRegistryRunning(); !waiting.empty()) {
        std::fflush(stdout);
        std::fprintf(stderr, "The top-level await of %s was never settled\n", waiting.front().c_str());
        return 13;
    }
    return 0;
}

}  // namespace bronze::cli
