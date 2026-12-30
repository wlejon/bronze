#pragma once

// Names that are looked for at run time: the `with` statement (ECMA-262 14.11)
// and `eval` called by name (19.2.1), as a rewrite of the tree. The parser
// keeps the object of a `with` in a constant no source can name,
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
// Strict code reads and writes `__bronze_with_kept(withobj.0, "x").x`, which
// throws if the property went after it was found.
//
// A name bound inside the statement, and all code outside one, stays as it was
// written.
//
// `eval(text)` hands over the scope it is called in:
//
//     __bronze_direct_eval(eval, <its this>, "n;a,!b|=|@|c", [access, evalvars.0, withobj.0], text)
//
// The string is the scope for the compile of the text (ast::Module::evalCode):
// the names of the scopes around the call, innermost first, a `!` before one a
// let, const or class declares; `@` where a `with` object comes between them;
// `=` where the variables a sloppy text declares go. Before the `;`, an `s`
// says that the caller is strict, which makes the text strict, an `n` that
// `new.target` means something there, a `p` and a `c` that `super.x` and
// `super()` do, an `a` that `arguments` may not be written (a class field's
// initializer), and the private names in scope follow, as `#x,#y`. `access` is
// an arrow function that reads and writes by number: 0 is `this`, 1
// `new.target`, 2 `super[key]`, 3 `super(...args)`, then come the private
// names and then the names. It gives its caller what a closure there would see:
// the dead zone, a constant's TypeError, `this` before `super()`.
//
// The variables go into an object of the function that calls `eval` in sloppy
// code (`const evalvars.0 = { __proto__: null }`), which every name that is not
// the function's own asks first, as if the function's body were in a `with` of
// it. In a classic script's top level and in an indirect eval they are the
// global object's.
//
// Eval code is compiled inside the objects its scope names, and inside one
// more, `evalframe.N`, for each run of names between them: an accessor for each
// of the names the text mentions. A private name of the class around the call,
// and a `super.x`, are references through `access` as well:
//
//     o.#x = v     ->  evalprivate.0(4, o, false).value = v
//     super.m(a)   ->  evalsuper.0(<this>, "m").call(a)
//
// The functions are the runtime's (runtime/with_scope.h, runtime/eval_scope.h).

#include <cstdint>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "support/diagnostics.h"
#include "support/source.h"

namespace bronze::with_scope {

// The statement as the block above. `ordinal` tells its constant from every
// other of the program.
ast::StmtPtr makeStatement(ast::ExprPtr object, std::vector<ast::StmtPtr> body, const std::string& ordinal,
                           Span span);

// The constant `s` declares when it is the one of a `with` block, else null:
// what follows it in its list is in the object's scope.
const std::string* objectBinding(const ast::Stmt* s);

// Whether the call is of `eval` by its name, which is a direct eval unless the
// name is bound to something else.
bool namesEval(const ast::Call& call);

// Whether the caller an ast::Module::evalCode describes is strict.
bool isStrictScope(const std::string& evalCode);

// Has every such name of the module ask, and makes eval code what it is in its
// scope.
void resolveNames(ast::Module& module, uint16_t fileId, DiagnosticSink& diags);

}  // namespace bronze::with_scope
