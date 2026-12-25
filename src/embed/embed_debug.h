#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "embed/embed.h"
#include "support/debug_script.h"

// Debugging running programs: breakpoints, stepping, the stack with what every
// frame can see, and tables of what a line saw.
//
// Code is debuggable when it was compiled while a debugger was attached. Such
// a file calls a small helper before each statement (modules/instrument.h);
// everything compiled otherwise, the code cache and ahead-of-time modules
// included, is what it always is and pays nothing. A host that turns debugging
// on for a page therefore reloads it.
//
// attach, detach, breakpoints, modes, pause requests, lists and records may be
// used from any thread. What a `Paused` gives belongs to the thread that is
// paused, for as long as Delegate::paused runs.
namespace bronze::embed::debug {

struct Location {
    std::string file;
    uint32_t line = 0;    // 1-based; 0: unknown
    uint32_t column = 0;  // 1-based, in bytes
};

enum class PauseReason : uint8_t {
    Step,
    Breakpoint,
    DebuggerStatement,
    Exception,
    Requested,
    PropertyWrite,
};
BRONZE_EMBED_API const char* pauseReasonName(PauseReason reason);

enum class Resume : uint8_t { Continue, StepOver, StepIn, StepOut };

enum class ExceptionMode : uint8_t { None, Uncaught, All };

struct BreakpointSpec {
    // A place in a file: as it was written when a source map says so, else as
    // it was compiled. The file is a path, or the end of one. A line nothing
    // starts on means the next that something does.
    std::string file;
    uint32_t line = 0;
    uint32_t column = 0;  // 0: the line's first statement
    // Or, without a file, a function by name: every one called so.
    std::string function;

    // Counts as reached only when this is true in the frame.
    std::string condition;
    // The first `ignore` times it is reached do not count.
    uint32_t ignore = 0;
    // Logs the text, each `{expression}` replaced by its value, and goes on.
    std::string logMessage;
    // Adds a row to the breakpoint's table and goes on: the value of each of
    // `expressions`, or of what the statement itself reads and, once it has
    // run, of what it wrote.
    bool record = false;
    std::vector<std::string> expressions;
    uint32_t maxRows = 1000;
};

struct BreakpointStatus {
    bool verified = false;  // some script loaded has the place
    Location location;      // where it is, when verified
    uint32_t hits = 0;
};

struct RecordTable {
    uint32_t breakpoint = 0;
    Location location;
    std::vector<std::string> columns;
    std::vector<std::vector<std::string>> rows;  // a cell per column, as text
    uint64_t dropped = 0;                        // rows past BreakpointSpec::maxRows
};
// The table as aligned text, for a terminal.
BRONZE_EMBED_API std::string formatTable(const RecordTable& table);

struct ScriptInfo {
    uint32_t id = 0;
    std::string file;
    // The files it was made from, when a source map names them.
    std::vector<std::string> sources;
};

struct ThreadInfo {
    uint64_t id = 0;
    std::string name;
    bool paused = false;
};

struct Frame {
    std::string function;  // "" for a file's top level
    uint32_t script = 0;
    Location location;  // as written
    Location compiled;  // in the text that was compiled
    // Not running: an async function waiting for the frames before it.
    bool waiting = false;
};

struct Scope {
    DebugScope::Kind kind = DebugScope::Kind::Block;
    std::vector<std::string> names;
};

struct Variable {
    std::string name;
    Persistent value;  // an accessor's getter, when `accessor`
    bool constant = false;
    // A `let` or `const` whose declaration has not run.
    bool uninitialized = false;
    bool accessor = false;
    bool enumerable = true;
};

class PausedImpl;

class BRONZE_EMBED_API Paused {
public:
    explicit Paused(PausedImpl& impl) : impl_(impl) {}
    Paused(const Paused&) = delete;
    Paused& operator=(const Paused&) = delete;

    PauseReason reason() const;
    uint64_t thread() const;
    // The breakpoints reached, for PauseReason::Breakpoint.
    const std::vector<uint32_t>& breakpoints() const;
    // What was thrown, for PauseReason::Exception; what was written, for
    // PauseReason::PropertyWrite.
    Value value() const;
    // Nothing on the stack will catch it (Exception).
    bool uncaught() const;
    // "count: 3 -> 4" (PropertyWrite).
    const std::string& write() const;

    // Innermost first; then the async functions waiting for the outermost.
    const std::vector<Frame>& frames() const;
    // Innermost first.
    std::vector<Scope> scopes(size_t frame);
    std::vector<Variable> variables(size_t frame, size_t scope);
    // Undefined in a constructor before `super()`.
    Value thisValue(size_t frame);
    // `value` converted already. Thrown for a constant.
    CallResult setVariable(size_t frame, size_t scope, const std::string& name, Value value);
    // An expression, or statements whose last expression is the answer. Names
    // are the frame's, and assigning to one changes it there. No breakpoint
    // stops it. `await` gives what a promise is settled with; one still
    // pending is an error, since nothing else of the program runs here.
    CallResult evaluate(std::string_view text, size_t frame = 0);

    // The names and plain member paths the frame's statement itself reads and
    // writes (`x`, `this.items.length`).
    std::vector<std::string> mentioned(size_t frame) const;
    // The statement that gave one of them its value, as far as the text tells:
    // the nearest before it in the function, else the only one elsewhere.
    std::optional<Location> writtenAt(size_t frame, const std::string& path) const;

    // An object's own properties, a Map's and a Set's entries, and its
    // prototype as `[[Prototype]]`. Runs no getter.
    std::vector<Variable> properties(Value object, uint32_t limit = 1000);
    CallResult setProperty(Value object, const std::string& name, Value value);
    // Pauses whenever the property is assigned. 0 when it is not an own data
    // property that can be watched.
    uint32_t watchProperty(Value object, const std::string& name);
    void unwatchProperty(uint32_t watch);

private:
    PausedImpl& impl_;
};

// The value on one line, at most about `limit` bytes of it. Runs no getter.
BRONZE_EMBED_API std::string describe(Value v, size_t limit = 200);

class BRONZE_EMBED_API Delegate {
public:
    virtual ~Delegate();
    // On the thread that reached the place; its program goes on when this
    // returns. Several threads may be here at once.
    virtual Resume paused(Paused& at) = 0;
    // A file was compiled for debugging, on the thread that compiled it.
    // Breakpoints set here are there before it runs.
    virtual void scriptLoaded(const ScriptInfo& script);
    // A log breakpoint's text, or that a condition could not be evaluated.
    virtual void logged(uint32_t breakpoint, const Location& at, const std::string& text);
    // A breakpoint set earlier found its place.
    virtual void breakpointResolved(uint32_t breakpoint, const BreakpointStatus& status);
};

// One debugger at a time: false when there is one. The delegate stays alive
// until detach has returned, which waits for no thread: a paused one is let go
// by its own `paused` returning.
BRONZE_EMBED_API bool attach(Delegate* delegate);
// Forgets every breakpoint, step and watch. What was compiled keeps its
// checks and stops nowhere.
BRONZE_EMBED_API void detach();
BRONZE_EMBED_API bool attached();

BRONZE_EMBED_API uint32_t setBreakpoint(BreakpointSpec spec);
BRONZE_EMBED_API bool removeBreakpoint(uint32_t id);
BRONZE_EMBED_API BreakpointStatus breakpointStatus(uint32_t id);
BRONZE_EMBED_API std::optional<RecordTable> recordTable(uint32_t breakpoint);
BRONZE_EMBED_API void setExceptionMode(ExceptionMode mode);
// Stops a thread, or every thread for 0, at its next statement.
BRONZE_EMBED_API void requestPause(uint64_t thread = 0);
// Has the calling thread stop at the first statement it runs next.
BRONZE_EMBED_API void pauseAtNextStatement();

BRONZE_EMBED_API std::vector<ScriptInfo> scripts();
// The text that was compiled; empty for an id nothing has.
BRONZE_EMBED_API std::string scriptText(uint32_t id);
// Where a breakpoint could be, in lines [from, to] of a file.
BRONZE_EMBED_API std::vector<Location> breakpointLocations(const std::string& file, uint32_t from, uint32_t to);
BRONZE_EMBED_API std::vector<ThreadInfo> threads();
BRONZE_EMBED_API void nameThread(std::string name);

// ---- for the evaluator (src/eval), not for hosts ---------------------------

// How expressions are compiled, given by the evaluator, which this module
// must not depend on.
struct Snippet {
    // The source of `(function (%scope name%) { … })`, called with the
    // frame's `this` and an object that has `names`; one that `awaits` takes
    // a second argument, a function that gives a promise's value at once.
    std::string source;
    std::vector<std::string> names;
    bool awaits = false;
};
struct SnippetCompiler {
    // Rewrites `text` to read each name `known` accepts from the object.
    bool (*rewrite)(std::string_view text, const std::function<bool(const std::string&)>& known, Snippet& out,
                    std::string& error);
    // Runs a script compiled without checks in the current realm, with no
    // microtask checkpoint, and gives its completion value.
    CallResult (*run)(const std::string& source, const std::string& name);
};
BRONZE_EMBED_API void setSnippetCompiler(const SnippetCompiler* compiler);

// Where a compile on this thread hands its scripts; empty when they are to be
// compiled as usual.
BRONZE_EMBED_API DebugScriptSink scriptSink();

// Around the run of a program's top level: makes the helper its code calls,
// and takes off the stack what a throw left there.
class BRONZE_EMBED_API ProgramRun {
public:
    ProgramRun();
    ~ProgramRun();
    ProgramRun(const ProgramRun&) = delete;
    ProgramRun& operator=(const ProgramRun&) = delete;
    // The top level threw: its frame is still there to be looked at.
    void threw(Value thrown);

private:
    bool active_ = false;
    Persistent top_;
};

}  // namespace bronze::embed::debug
