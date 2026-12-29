#pragma once

// The parts of direct eval (parse/with_scope.h) that need no scopes.

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "support/diagnostics.h"

namespace bronze::with_scope {

// The first part of an ast::Module::evalCode: what the caller lets the text
// write.
struct Caller {
    bool direct = false;
    bool strict = false;
    bool hasNewTarget = false;
    bool superMember = false;
    bool superCall = false;
    bool argumentsBarred = false;
    std::vector<std::string> privateNames;
    size_t end = 0;  // where the names in scope begin
    size_t firstName() const;  // the number `access` knows the first of them by
    // And the one it knows a private name by, 0 for none.
    size_t numberOf(const std::string& privateName) const;
};
Caller readCaller(const std::string& evalCode);
std::string writeCaller(const ast::EvalSite& site, bool strict, bool hasNewTarget);

// What `access` answers for `super` and the private names of a call's place.
using Answers = std::vector<std::pair<size_t, std::vector<ast::StmtPtr>>>;
Answers siteAnswers(const ast::EvalSite& site, Span span);

// In eval code: a reference to a private name of the caller or through its
// `super`, as the property `value` of an object that reads and writes it.
ast::ExprPtr callersPrivate(size_t number, ast::ExprPtr object, bool optional, Span span);
ast::ExprPtr callersSuper(ast::ExprPtr key, Span span);
ast::ExprPtr callersSuperCall(std::vector<ast::ExprPtr> args, Span span);
ast::ExprPtr callersPrivateIn(size_t number, ast::ExprPtr object, Span span);
// Whether `e` is one of the first two; `maker` is kPrivate or kSuper.
bool isCallersReference(const ast::Expr* e, const char* maker);
// The functions that make those objects, for the head of the text.
std::vector<ast::StmtPtr> referenceMakers(const Caller& caller, Span span);

// Whether a function's body has a direct eval of its own, one in a function
// inside it left out.
bool callsEval(std::vector<ast::StmtPtr>& body);

// `this` and `new.target` of eval code are its caller's, wherever no function
// or class of its own has them. Not `direct`: `this` is the global object.
void takeCallersThis(std::vector<ast::StmtPtr>& body, bool direct, bool hasNewTarget, DiagnosticSink& diags);

}  // namespace bronze::with_scope
