// `bronze debug` driven by a list of steps, or by none: the program runs, stops
// where it was asked to, and what is there is printed as text. For looking
// inside a program without adding prints to it.

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <utility>

#include "cli/debug_cmd.h"
#include "embed/embed.h"
#include "modules/json_file.h"

namespace bronze::cli {

namespace {

namespace debug = embed::debug;

constexpr size_t kMaxStackLines = 20;
constexpr uint32_t kMaxUntilStops = 100000;

void print(const std::string& line) { std::printf("%s\n", line.c_str()); }

std::string placeText(const debug::Location& at) {
    return at.file + ":" + std::to_string(at.line) + ":" + std::to_string(at.column);
}

std::string functionText(const debug::Frame& f) { return f.function.empty() ? "(top level)" : f.function; }

const char* scopeText(DebugScope::Kind kind) {
    switch (kind) {
        case DebugScope::Kind::Module: return "module";
        case DebugScope::Kind::Function: return "function";
        case DebugScope::Kind::Block: return "block";
        case DebugScope::Kind::Catch: return "catch";
        case DebugScope::Kind::With: return "with";
    }
    return "";
}

// The lines of the files a program was written in: from disk, or as compiled.
class SourceLines {
public:
    std::string line(const debug::Frame& frame) {
        const debug::Location& at = frame.location;
        std::vector<std::string>& lines = read(at.file, frame.script);
        if (at.line == 0 || at.line > lines.size()) return {};
        return lines[at.line - 1];
    }

private:
    std::vector<std::string>& read(const std::string& file, uint32_t script) {
        const auto known = files_.find(file);
        if (known != files_.end()) return known->second;
        std::string text;
        std::ifstream in(file, std::ios::binary);
        if (in) {
            std::ostringstream all;
            all << in.rdbuf();
            text = all.str();
        } else {
            text = debug::scriptText(script);
        }
        std::vector<std::string> lines;
        std::istringstream split(text);
        for (std::string l; std::getline(split, l);) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            lines.push_back(l);
        }
        return files_.emplace(file, std::move(lines)).first->second;
    }
    std::map<std::string, std::vector<std::string>> files_;
};

class StepRunner : public debug::Delegate {
public:
    explicit StepRunner(const DebugPlan& plan) : plan_(plan) {}

    debug::Resume paused(debug::Paused& at) override {
        std::lock_guard<std::mutex> lock(mutex_);
        std::fflush(stderr);
        if (!until_.empty()) {
            const embed::CallResult r = at.evaluate(until_);
            const bool over = r.thrown || embed::toBool(r.value) || ++untilStops_ > kMaxUntilStops ||
                              at.reason() == debug::PauseReason::Breakpoint;
            if (!over) return debug::Resume::StepOver;
            if (r.thrown) print("  until " + until_ + ": " + debug::describe(r.value));
            until_.clear();
        }
        if (++stops_ > plan_.maxStops) {
            if (stops_ == plan_.maxStops + 1) print("(more than " + std::to_string(plan_.maxStops) + " stops: not shown)");
            return debug::Resume::Continue;
        }
        header(at);
        const debug::Resume how = steps(at);
        std::fflush(stdout);
        return how;
    }

    void logged(uint32_t, const debug::Location& at, const std::string& text) override {
        std::lock_guard<std::mutex> lock(logMutex_);
        print("[" + placeText(at) + "] " + text);
    }

private:
    void header(debug::Paused& at) {
        const std::vector<debug::Frame>& frames = at.frames();
        std::string line = "* stopped: " + std::string(debug::pauseReasonName(at.reason()));
        if (at.reason() == debug::PauseReason::Exception) {
            line += at.uncaught() ? " (uncaught) " : " (caught) ";
            line += debug::describe(at.value());
        }
        if (at.reason() == debug::PauseReason::PropertyWrite) line += " " + at.write();
        if (!frames.empty()) {
            line += " at " + placeText(frames.front().location) + " in " + functionText(frames.front());
        }
        if (at.thread() != 1) line += " [thread " + std::to_string(at.thread()) + "]";
        print(line);
        if (!frames.empty()) source(frames.front());
    }

    void source(const debug::Frame& frame) {
        const std::string text = lines_.line(frame);
        if (!text.empty()) print("  " + std::to_string(frame.location.line) + " | " + text);
    }

    void stack(debug::Paused& at) {
        const std::vector<debug::Frame>& frames = at.frames();
        bool waiting = false;
        for (size_t i = 0; i < frames.size() && i < kMaxStackLines; ++i) {
            if (frames[i].waiting && !waiting) print("  -- awaited by --");
            waiting = frames[i].waiting;
            print("  #" + std::to_string(i) + " " + functionText(frames[i]) + "  " + placeText(frames[i].location));
        }
        if (frames.size() > kMaxStackLines) {
            print("  (" + std::to_string(frames.size() - kMaxStackLines) + " more)");
        }
    }

    // What the innermost frame sees up to its function; at a file's top level,
    // the file's own.
    void locals(debug::Paused& at) {
        if (at.frames().empty()) return;
        const bool inFunction = !at.frames().front().function.empty();
        if (inFunction) {
            const embed::Value self = at.thisValue(0);
            if (!self.isUndefined()) print("  this = " + debug::describe(self));
        }
        const std::vector<debug::Scope> scopes = at.scopes(0);
        for (size_t s = 0; s < scopes.size(); ++s) {
            const bool module = scopes[s].kind == DebugScope::Kind::Module;
            if (module && s != 0 && inFunction) break;
            for (const debug::Variable& v : at.variables(0, s)) {
                if (module && embed::isFunction(v.value.get())) continue;
                const std::string value = v.uninitialized ? "(not initialized yet)" : debug::describe(v.value.get());
                print("  " + v.name + " = " + value + (s == 0 ? "" : std::string("  (") + scopeText(scopes[s].kind) + ")"));
            }
            if (scopes[s].kind == DebugScope::Kind::Function) break;
        }
    }

    debug::Resume steps(debug::Paused& at) {
        if (plan_.steps.empty()) {
            stack(at);
            locals(at);
            return debug::Resume::Continue;
        }
        while (next_ < plan_.steps.size()) {
            const DebugStep& step = plan_.steps[next_++];
            switch (step.kind) {
                case DebugStep::Kind::Continue: return debug::Resume::Continue;
                case DebugStep::Kind::Next: return debug::Resume::StepOver;
                case DebugStep::Kind::In: return debug::Resume::StepIn;
                case DebugStep::Kind::Out: return debug::Resume::StepOut;
                case DebugStep::Kind::Until:
                    until_ = step.text;
                    untilStops_ = 0;
                    return debug::Resume::StepOver;
                case DebugStep::Kind::Eval: evaluate(at, step.text); break;
                case DebugStep::Kind::Set: evaluate(at, step.text + " = (" + step.value + ")"); break;
                case DebugStep::Kind::Watch: watch(at, step.text); break;
                case DebugStep::Kind::Locals: locals(at); break;
                case DebugStep::Kind::Stack: stack(at); break;
                case DebugStep::Kind::Source: nearby(at); break;
            }
        }
        return debug::Resume::Continue;
    }

    void evaluate(debug::Paused& at, const std::string& text) {
        const embed::CallResult r = at.evaluate(text);
        print("  " + text + (r.thrown ? " threw " : " -> ") + debug::describe(r.value, 1000));
    }

    // `object.name`, by the last dot.
    void watch(debug::Paused& at, const std::string& path) {
        const size_t dot = path.rfind('.');
        const embed::CallResult object =
            dot == std::string::npos ? embed::CallResult{} : at.evaluate(path.substr(0, dot));
        const bool watching = dot != std::string::npos && !object.thrown &&
                              at.watchProperty(object.value, path.substr(dot + 1)) != 0;
        print("  " + std::string(watching ? "watching " : "cannot watch ") + path);
    }

    void nearby(debug::Paused& at) {
        if (at.frames().empty()) return;
        debug::Frame frame = at.frames().front();
        const uint32_t line = frame.location.line;
        for (uint32_t l = line > 3 ? line - 3 : 1; l <= line + 3; ++l) {
            frame.location.line = l;
            const std::string text = lines_.line(frame);
            print(std::string(l == line ? "> " : "  ") + std::to_string(l) + " | " + text);
        }
    }

    const DebugPlan& plan_;
    std::mutex mutex_;
    std::mutex logMutex_;
    SourceLines lines_;
    size_t next_ = 0;
    uint32_t stops_ = 0;
    std::string until_;
    uint32_t untilStops_ = 0;
};

std::string specText(const debug::BreakpointSpec& spec) {
    return spec.file.empty() ? spec.function : spec.file + ":" + std::to_string(spec.line);
}

// ---- reading a plan --------------------------------------------------------

using modules::jsonMember;
using modules::jsonText;

uint32_t numberOf(const json::Value* v, uint32_t otherwise) {
    return v && v->kind == json::Value::Kind::Number && v->number >= 0 && v->number < 4e9
               ? static_cast<uint32_t>(v->number)
               : otherwise;
}

bool isTrue(const json::Value* v) { return v && v->kind == json::Value::Kind::Bool && v->boolean; }

std::vector<std::string> textsOf(const json::Value* v) {
    std::vector<std::string> out;
    if (!v || v->kind != json::Value::Kind::Array) return out;
    for (const auto& e : v->elements) out.push_back(jsonText(e.get()));
    return out;
}

bool readBreakpoint(const json::Value& v, debug::BreakpointSpec& spec, std::string& error) {
    if (v.kind != json::Value::Kind::Object) {
        error = "a breakpoint is an object: { \"file\", \"line\" } or { \"function\" }";
        return false;
    }
    spec.file = jsonText(jsonMember(v, "file"));
    spec.line = numberOf(jsonMember(v, "line"), 0);
    spec.column = numberOf(jsonMember(v, "column"), 0);
    spec.function = jsonText(jsonMember(v, "function"));
    spec.condition = jsonText(jsonMember(v, "condition"));
    spec.ignore = numberOf(jsonMember(v, "ignore"), 0);
    spec.logMessage = jsonText(jsonMember(v, "log"));
    spec.maxRows = numberOf(jsonMember(v, "maxRows"), spec.maxRows);
    if (const json::Value* record = jsonMember(v, "record")) {
        spec.record = isTrue(record) || record->kind == json::Value::Kind::Array;
        spec.expressions = textsOf(record);
    }
    if (spec.function.empty() && (spec.file.empty() || spec.line == 0)) {
        error = "a breakpoint needs \"file\" and \"line\", or \"function\"";
        return false;
    }
    return true;
}

bool readStep(const json::Value& v, DebugStep& step, std::string& error) {
    using Kind = DebugStep::Kind;
    static const std::map<std::string, Kind> plain = {
        {"continue", Kind::Continue}, {"next", Kind::Next},     {"in", Kind::In},         {"out", Kind::Out},
        {"locals", Kind::Locals},     {"stack", Kind::Stack},   {"source", Kind::Source},
    };
    static const std::map<std::string, Kind> withText = {
        {"until", Kind::Until}, {"eval", Kind::Eval}, {"set", Kind::Set}, {"watch", Kind::Watch}};
    if (v.kind == json::Value::Kind::String) {
        const auto it = plain.find(jsonText(&v));
        if (it != plain.end()) {
            step.kind = it->second;
            return true;
        }
    }
    for (const auto& [name, kind] : withText) {
        const json::Value* text = jsonMember(v, name);
        if (!text || text->kind != json::Value::Kind::String) continue;
        step.kind = kind;
        step.text = jsonText(text);
        if (kind == Kind::Set) {
            const json::Value* to = jsonMember(v, "to");
            if (!to || to->kind != json::Value::Kind::String) {
                error = "{ \"set\": \"name\", \"to\": \"expression\" }: \"to\" is missing or not text";
                return false;
            }
            step.value = jsonText(to);
        }
        return true;
    }
    error =
        "a step is \"continue\", \"next\", \"in\", \"out\", \"locals\", \"stack\", \"source\", or an object with "
        "\"until\", \"eval\", \"set\" and \"to\", or \"watch\"";
    return false;
}

}  // namespace

bool readDebugPlan(const std::string& path, DebugProgram& program, DebugPlan& plan, std::string& error) {
    std::string text;
    if (!modules::readTextFile(path, text)) {
        error = "cannot read " + path;
        return false;
    }
    const json::ValuePtr root = json::parse(modules::jsonUnits(modules::blankJsonComments(text)), error);
    if (!root || root->kind != json::Value::Kind::Object) {
        error = path + ": " + (error.empty() ? "expected an object" : error);
        return false;
    }
    if (const std::string file = jsonText(jsonMember(*root, "program")); program.file.empty() && !file.empty()) {
        // Beside the script, unless there is one where the command runs.
        const std::filesystem::path beside = std::filesystem::path(path).parent_path() / file;
        std::error_code ec;
        program.file = std::filesystem::exists(file, ec) ? file : beside.generic_string();
    }
    if (program.args.empty()) program.args = textsOf(jsonMember(*root, "args"));
    plan.stopOnEntry = isTrue(jsonMember(*root, "stopOnEntry"));
    plan.maxStops = numberOf(jsonMember(*root, "maxStops"), plan.maxStops);
    if (const std::string mode = jsonText(jsonMember(*root, "exceptions")); !mode.empty()) {
        if (mode == "none") plan.exceptions = debug::ExceptionMode::None;
        else if (mode == "uncaught") plan.exceptions = debug::ExceptionMode::Uncaught;
        else if (mode == "all") plan.exceptions = debug::ExceptionMode::All;
        else {
            error = path + ": \"exceptions\" is \"none\", \"uncaught\" or \"all\"";
            return false;
        }
    }
    if (const json::Value* list = jsonMember(*root, "breakpoints"); list && list->kind == json::Value::Kind::Array) {
        for (const auto& e : list->elements) {
            debug::BreakpointSpec spec;
            if (!readBreakpoint(*e, spec, error)) {
                error = path + ": " + error;
                return false;
            }
            plan.breakpoints.push_back(std::move(spec));
        }
    }
    if (const json::Value* list = jsonMember(*root, "steps"); list && list->kind == json::Value::Kind::Array) {
        for (const auto& e : list->elements) {
            DebugStep step;
            if (!readStep(*e, step, error)) {
                error = path + ": " + error;
                return false;
            }
            plan.steps.push_back(std::move(step));
        }
    }
    return true;
}

int runDebugPlan(const DebugProgram& program, const DebugPlan& plan) {
    embed::setupIo();
    StepRunner runner(plan);
    debug::attach(&runner);
    std::vector<uint32_t> ids;
    for (const debug::BreakpointSpec& spec : plan.breakpoints) ids.push_back(debug::setBreakpoint(spec));
    debug::setExceptionMode(plan.exceptions);
    if (plan.stopOnEntry) debug::pauseAtNextStatement();

    const auto report = [&] {
        for (size_t i = 0; i < ids.size(); ++i) {
            const std::string place = specText(plan.breakpoints[i]);
            const debug::BreakpointStatus status = debug::breakpointStatus(ids[i]);
            if (!status.verified) print("* " + place + ": nothing there to stop at");
            else if (status.hits == 0) print("* " + place + ": not reached");
            const std::optional<debug::RecordTable> table = debug::recordTable(ids[i]);
            if (table && !table->rows.empty()) {
                print("* recorded at " + placeText(table->location));
                std::fputs(debug::formatTable(*table).c_str(), stdout);
            }
        }
        debug::detach();
        std::fflush(stdout);
    };
    std::string uncaught;
    const int code = runDebugged(program, uncaught, report);
    if (!uncaught.empty()) std::fprintf(stderr, "%s\n", uncaught.c_str());
    return code;
}

}  // namespace bronze::cli
