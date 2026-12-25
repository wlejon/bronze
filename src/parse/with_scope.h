#pragma once

// The `with` statement (ECMA-262 14.11), as a rewrite of the tree. The parser
// keeps the object in a constant no source can name,
//
//     { const withobj.0 = __bronze_with_object(<expr>); { <body> } }
//
// and `resolveNames` then finds every name whose way out to its binding passes
// such a constant and has it ask the object first, at run time:
//
//     x        ->  __bronze_with_has(withobj.0, "x") ? withobj.0.x : x
//     x = v    ->  ((ref, value) => ref !== undefined ? ref.x = value : x = value)(
//                      __bronze_with_find("x", withobj.0), v)
//     x(a)     ->  __bronze_with_bind(__bronze_with_find("x", withobj.0), <x>)(a)
//
// A name bound inside the statement, and all code outside one, stays as it was
// written. The four functions are the runtime's (runtime/with_scope.h).

#include <cstdint>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "support/source.h"

namespace bronze::with_scope {

// The statement as the block above. `ordinal` tells its constant from every
// other of the program.
ast::StmtPtr makeStatement(ast::ExprPtr object, std::vector<ast::StmtPtr> body, const std::string& ordinal,
                           Span span);

// The constant `s` declares when it is the one of a `with` block, else null:
// what follows it in its list is in the object's scope.
const std::string* objectBinding(const ast::Stmt* s);

// `strict` is the mode of the list itself; functions carry their own.
void resolveNames(std::vector<ast::StmtPtr>& body, bool strict, uint16_t fileId);

}  // namespace bronze::with_scope
