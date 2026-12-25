#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "embed/embed_debug.h"
#include "modules/modules.h"

// `bronze debug`: a program run under the debugger (embed/embed_debug.h),
// driven by an editor over the Debug Adapter Protocol or by a list of steps.
namespace bronze::cli {

// Null when the command line is not `bronze debug …`.
std::optional<int> runDebugCommand(int argc, char** argv);

struct DebugProgram {
    std::string file;
    std::vector<std::string> args;
    modules::CompileSettings settings;
};

struct DebugStep {
    enum class Kind { Continue, Next, In, Out, Until, Eval, Set, Watch, Locals, Stack, Source };
    Kind kind = Kind::Continue;
    std::string text;   // the expression; for Set, what is written
    std::string value;  // for Set, the expression it becomes
};

struct DebugPlan {
    std::vector<embed::debug::BreakpointSpec> breakpoints;
    embed::debug::ExceptionMode exceptions = embed::debug::ExceptionMode::Uncaught;
    bool stopOnEntry = false;
    uint32_t maxStops = 100;
    // Taken in order, over as many stops as they last. Empty: every stop
    // prints the stack and the variables, and goes on.
    std::vector<DebugStep> steps;
};

// Runs the program on this thread, as `bronze run` does; the exit code, with
// the report of what it threw in `uncaught`. `finished` runs when it has ended,
// by itself or by `Bronze.exit`, which does not return.
int runDebugged(const DebugProgram& program, std::string& uncaught, std::function<void()> finished);

int runDebugAdapter(DebugProgram program);
int runDebugPlan(const DebugProgram& program, const DebugPlan& plan);
// Reads a `--script` file over what the command line gave.
bool readDebugPlan(const std::string& path, DebugProgram& program, DebugPlan& plan, std::string& error);

}  // namespace bronze::cli
