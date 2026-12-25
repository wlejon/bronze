#pragma once

// The parts of direct eval (parse/with_scope.h) that need no scopes.

#include <string>
#include <vector>

#include "ast/ast.h"
#include "support/diagnostics.h"

namespace bronze::with_scope {

// Whether a function's body has a direct eval of its own, one in a function
// inside it left out.
bool callsEval(std::vector<ast::StmtPtr>& body);

// `this` and `new.target` of eval code are its caller's, wherever no function
// or class of its own has them. Not `direct`: `this` is the global object.
void takeCallersThis(std::vector<ast::StmtPtr>& body, bool direct, bool hasNewTarget, DiagnosticSink& diags);

}  // namespace bronze::with_scope
