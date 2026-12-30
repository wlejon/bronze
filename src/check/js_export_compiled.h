#pragma once

// What js_export.cpp writes atoms with, and a compiled function in its form.

#include "ast/ast.h"
#include "il/il.h"

#include <cstdint>
#include <optional>
#include <string>

namespace bronze::check::js_export {

struct NotWritten {
    std::string why;
};

// `'` and the UTF-16 code units of text as the compiler keeps it.
std::string text(const std::string& s);
// `#` and the bits of a Number.
std::string bits(double d);

// 8.4.2 IsAnonymousFunctionDefinition
bool isUnnamed(const ast::Expr& e);
// That, of the value of a computed key, which names it once it is made: a class
// with anything static would have its name before that, and is not written.
bool isNamedByKey(const ast::Expr& e);
// Whether a class extends something; none if it is no class.
std::optional<bool> classExtends(const ast::Node* node);

// (<`scope` if its first parameter is that, else `none`> <`this` if the next is that, else `none`> <how many parameters> <how many values> (<block> ...)),
// a block (<handler> (<parameters>) (<instruction> ...)), and an instruction
// (<op> <type> <type boxed> <result> #<number> <integer> <depth> <slot> <text> (<operands>) <target> <else target>)
std::string compiled(const il::Module& module, const il::Function& fn);

// How many slots the module's record has, none if there is no such record.
uint32_t slotsOfModule(const il::Module& module);
// The body that a function which can stop starts.
std::optional<uint32_t> startedBy(const il::Function& fn);
// Whether a constructor asks if a `super()` in it is the first: bronze's calls a function for another, and one that was read in
// (js_import.h) hands the first the object that `new` made.
bool asksForFirst(const il::Module& module, const il::Function& fn);

}  // namespace bronze::check::js_export
