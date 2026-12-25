#pragma once

// The declarative record of a realm's global environment (ECMA-262 9.1.1.4):
// the top-level `let`, `const` and `class` bindings of its classic scripts,
// which every other script, `new Function`, an indirect `eval` and a module
// read by bare name, ahead of the global object's properties.
//
// A script's bindings stay its own unit's: its code reads and writes them as
// it does any binding, and what is here is the way in for code compiled apart
// from it. eval/script_scope.cpp writes the calls below into a classic script:
//
//   __bronze_script_declare("A,B", "f,v")  at its start: the lexical names and
//       the var and function names it declares. SyntaxError, before any of it
//       has run, where a name is already declared the other way or twice
//       (16.1.7 GlobalDeclarationInstantiation steps 3-4). A lexical name is
//       in its dead zone from here on.
//   __bronze_script_const("A,B", A, B)     their values, once they have them.
//   __bronze_script_let("c,d", get, set)   `get(i)` reads the i-th name and
//       `set(i, v)` writes it: those that can change.
//
// A name leaves the dead zone when the call that follows its declaration runs.

#include <string>
#include <vector>

#include "runtime/value.h"

namespace bronze::runtime {

// One binding, held by the realm.
struct ScriptBinding {
    enum class State : uint8_t { DeadZone, Constant, Variable };
    State state = State::DeadZone;
    uint32_t index = 0;                     // Variable: which of the pair's names
    Value read = Value::fromUndefined();    // Constant: the value; Variable: `get`
    Value write = Value::fromUndefined();   // Variable: `set`
};

// Reads `name` where the current realm has it. ReferenceError in its dead
// zone. `cacheable` when the answer can never change.
bool rtScriptScopeRead(const std::string& name, Value& out, bool& cacheable);
// Writes `name` where the current realm has it: ReferenceError in its dead
// zone, TypeError for a constant.
bool rtScriptScopeWrite(const std::string& name, Value value);
// Whether the current realm has it.
bool rtScriptScopeHas(const std::string& name);
// The names, for a debugger.
std::vector<std::string> rtScriptScopeNames();
// Forgets every binding of the current realm: a page reloaded in it.
void rtScriptScopeClear();

// The three calls above, as the builtin ladder resolves them.
Value rtScriptScopeIntrinsic(const std::string& name);

}  // namespace bronze::runtime
