#pragma once

#include <vector>

#include "ast/ast.h"

namespace bronze {

// A top-level function declaration is a MUTABLE binding (9.1.1.1.5 for a
// module, 9.1.1.4 for a script): `function Ni() { return (Ni = …), Ni(…) }`,
// Babel's `_extends` helper, replaces itself on first call. Lowering compiles a
// top-level declaration as a static function, whose name nothing can rebind,
// so one the file writes where no inner binding shadows it
// (ts_rewrite::writesToTopLevelNames; a parameter or local of the same name
// in some method is not a write) becomes `var Ni = function () {…}` at the head of the
// body: initialized before any statement runs, as instantiation would, named
// `Ni` by NamedEvaluation, and with no name binding of its own inside, so a
// write in its body reaches the outer binding. An export of it is a live
// binding as any exported variable is.
//
// To be run on a body whose names are resolved (with_scope::resolveNames):
// what a direct `eval` may write is written there.
void rebindableFunctionsToVars(std::vector<ast::StmtPtr>& body);

}  // namespace bronze
