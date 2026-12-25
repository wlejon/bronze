#include "cli/debug_cmd.h"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string_view>
#include <utility>

#include "cli/driver_helpers.h"
#include "embed/embed.h"
#include "eval/eval.h"
#include "host/cli_sys.h"
#include "runtime/exception.h"
#include "runtime/gc.h"

namespace bronze::cli {

namespace {

bool toNumber(const std::string& text, uint32_t& out) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    out = static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    return true;
}

// `<file>:<line>[:<column>]`, or a function's name. A path may hold a colon of
// its own (`C:/a.js:3`), so the numbers are read from the end.
embed::debug::BreakpointSpec parsePlace(const std::string& text) {
    embed::debug::BreakpointSpec spec;
    std::string rest = text;
    uint32_t numbers[2] = {0, 0};
    int count = 0;
    while (count < 2) {
        const size_t colon = rest.rfind(':');
        uint32_t n = 0;
        if (colon == std::string::npos || !toNumber(rest.substr(colon + 1), n)) break;
        numbers[count++] = n;
        rest.resize(colon);
    }
    if (count == 0) {
        spec.function = text;
        return spec;
    }
    spec.file = rest;
    spec.line = count == 2 ? numbers[1] : numbers[0];
    spec.column = count == 2 ? numbers[0] : 0;
    return spec;
}

// `<place>` and what follows the first `mark` after it.
std::pair<std::string, std::string> splitAt(const std::string& text, char mark) {
    const size_t at = text.find(mark);
    if (at == std::string::npos) return {text, {}};
    return {text.substr(0, at), text.substr(at + 1)};
}

std::vector<std::string> splitTopLevel(const std::string& text) {
    std::vector<std::string> out;
    std::string item;
    int depth = 0;
    char quote = 0;
    for (char c : text) {
        if (quote != 0) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'' || c == '`') {
            quote = c;
        } else if (c == '(' || c == '[' || c == '{') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '}') {
            --depth;
        } else if (c == ',' && depth == 0) {
            if (!item.empty()) out.push_back(item);
            item.clear();
            continue;
        }
        item += c;
    }
    if (!item.empty()) out.push_back(item);
    return out;
}

// What runDebugged was given for the end of the program it runs.
std::function<void()>& finishing() {
    static std::function<void()> fn;
    return fn;
}

void finish() {
    eval::stopBackgroundCompiles();
    if (const std::function<void()> fn = std::exchange(finishing(), nullptr)) fn();
}

}  // namespace

int runDebugged(const DebugProgram& program, std::string& uncaught, std::function<void()> finished) {
    finishing() = std::move(finished);
    ShadowStackFrame rootFrame;
    eval::installDefaultDynamicHooks();
    host::installCliHost({program.args, host::ownExecutablePath(), &finish});
    const embed::CallResult res = eval::evalFile(program.file, eval::EvalOptions{.filename = program.file,
                                                                                 .hostGlobals = {"Bronze"},
                                                                                 .publishTopLevel = true,
                                                                                 .livesForProcess = true,
                                                                                 .settings = program.settings});
    const embed::Persistent thrown(res.value);
    if (res.thrown) uncaught = runtime::rtUncaughtReport(thrown.get());
    finish();
    return res.thrown ? 1 : 0;
}

std::optional<int> runDebugCommand(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) != "debug") return std::nullopt;
    if (argc >= 3 && (std::string_view(argv[2]) == "--help" || std::string_view(argv[2]) == "-h")) return std::nullopt;

    DebugProgram program;
    program.settings = commandLineSettings();
    DebugPlan plan;
    bool planned = false;
    std::string script;
    std::string error;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (!program.file.empty()) {
            if (arg == "--" && program.args.empty()) ++i;
            for (; i < argc; ++i) program.args.emplace_back(argv[i]);
            break;
        }
        if (takeCompileSetting(arg, i, argc, argv, program.settings, error)) {
            if (!error.empty()) return fail(error);
            continue;
        }
        std::string value;
        const auto takes = [&](const char* name) {
            return takeFlagValue(arg, name, i, argc, argv, value, error);
        };
        if (takes("--script")) {
            script = value;
        } else if (takes("--break")) {
            auto [place, condition] = splitAt(value, '?');
            plan.breakpoints.push_back(parsePlace(place));
            plan.breakpoints.back().condition = condition;
        } else if (takes("--log")) {
            auto [place, text] = splitAt(value, '=');
            plan.breakpoints.push_back(parsePlace(place));
            plan.breakpoints.back().logMessage = text.empty() ? "reached" : text;
        } else if (takes("--record")) {
            auto [place, expressions] = splitAt(value, '=');
            plan.breakpoints.push_back(parsePlace(place));
            plan.breakpoints.back().record = true;
            plan.breakpoints.back().expressions = splitTopLevel(expressions);
        } else if (takes("--exceptions")) {
            if (value == "none") plan.exceptions = embed::debug::ExceptionMode::None;
            else if (value == "uncaught") plan.exceptions = embed::debug::ExceptionMode::Uncaught;
            else if (value == "all") plan.exceptions = embed::debug::ExceptionMode::All;
            else return fail("error: --exceptions takes none, uncaught or all\n");
        } else if (arg == "--dap") {
            continue;
        } else if (!arg.empty() && arg[0] == '-') {
            return fail("error: unknown flag " + arg + " for bronze debug\n");
        } else {
            program.file = arg;
            continue;
        }
        if (!error.empty()) return fail(error);
        planned = true;
    }
    if (!script.empty() && !readDebugPlan(script, program, plan, error)) return fail("error: " + error + "\n");
    if (!planned) return runDebugAdapter(std::move(program));
    if (program.file.empty()) return fail("error: missing <file>\n");
    return runDebugPlan(program, plan);
}

}  // namespace bronze::cli
