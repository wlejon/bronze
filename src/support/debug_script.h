#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// What a file compiled for debugging says about itself: the places it can stop
// at, the functions and scopes they are in. The module loader makes one as it
// instruments a file (modules/instrument.h) and the debugger keeps it
// (embed/embed_debug.h); neither knows the other.
namespace bronze {

enum class DebugSiteKind : uint8_t {
    Statement,
    // A loop's test or its update, evaluated once per iteration.
    LoopHead,
    // A function's closing brace, or the end of a file.
    End,
    // A `debugger` statement.
    Debugger,
};

struct DebugSite {
    uint32_t line = 1;    // 1-based, in the text that was compiled
    uint32_t column = 1;  // 1-based, in bytes
    DebugSiteKind kind = DebugSiteKind::Statement;
    uint32_t function = 0;  // index into DebugScript::functions
    uint32_t scope = 0;     // index into DebugScript::scopes
    // Inside the body of a `try` with a `catch`, in the same function.
    bool caught = false;
    // Source text of what the statement itself reads and writes: names and
    // plain member paths (`x`, `this.items.length`), nothing that calls.
    std::vector<std::string> reads;
    std::vector<std::string> writes;
};

struct DebugFunction {
    std::string name;  // "" for the file's top level
    uint32_t line = 1;
    uint32_t column = 1;
    uint32_t firstSite = 0;  // index into DebugScript::sites
    bool async = false;
    bool generator = false;
    uint32_t endLine = 1;  // past its last character
    uint32_t endColumn = 1;
};

struct DebugName {
    std::string name;
    bool constant = false;  // what the debugger may not write
};

struct DebugScope {
    // A With has no names of its own: its object has whichever it has when
    // it is asked, by the closure's kDebugScopeObject.
    enum class Kind : uint8_t { Module, Function, Block, Catch, With };
    static constexpr uint32_t kNoParent = UINT32_MAX;
    Kind kind = Kind::Block;
    uint32_t parent = kNoParent;
    // A name's index is what the scope's closure takes to read or write it.
    std::vector<DebugName> names;
};

// What a scope's closure takes in place of a name's index.
inline constexpr int kDebugScopeThis = -1;
inline constexpr int kDebugScopeParent = -2;
inline constexpr int kDebugScopeObject = -3;

struct DebugScript {
    std::string file;
    std::string text;
    std::vector<DebugSite> sites;
    std::vector<DebugFunction> functions;
    std::vector<DebugScope> scopes;
};

// Takes a script and answers the number its first site has in the process; the
// rest follow it. 0 when there is no room for it: the file then runs without
// stopping anywhere.
using DebugScriptSink = std::function<uint32_t(DebugScript&&)>;

// The global the instrumented code calls (embed/embed_debug_prelude.cpp makes
// its value). No source can spell it.
inline constexpr const char* kDebuggerGlobal = "%debugger";

}  // namespace bronze
