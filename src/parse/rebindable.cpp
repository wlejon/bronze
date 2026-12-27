#include "parse/rebindable.h"

#include <memory>
#include <set>
#include <string>
#include <utility>

#include "ast/assigned.h"
#include "ast/ast.h"
#include "ast/mutate.h"
#include "ast/queries.h"
#include "parse/parser_ts_rewrite.h"

namespace bronze {

using namespace ast;

void rebindableFunctionsToVars(std::vector<StmtPtr>& body) {
    std::set<std::string> declared;
    for (const auto& s : body) {
        if (const auto* fn = ast::exactAs<const FunctionDecl*>(s.get()); fn && !fn->name.empty()) {
            declared.insert(fn->name);
        }
    }
    if (declared.empty()) return;
    std::set<std::string> rebound;
    if (auto written = ts_rewrite::writesToTopLevelNames(body, declared)) {
        rebound = std::move(*written);
    } else {
        for (auto& n : ast::getDeeplyReboundNames(body)) {
            if (declared.count(n) != 0) rebound.insert(std::move(n));
        }
    }
    if (rebound.empty()) return;
    std::vector<StmtPtr> hoisted;
    for (auto& s : body) {
        auto* fn = ast::nodeAs<FunctionDecl*>(s.get());
        if (!fn || fn->name.empty() || rebound.count(fn->name) == 0) continue;
        auto expr = std::make_unique<FunctionExpr>();
        expr->span = fn->span;
        expr->params = std::move(fn->params);
        expr->returnType = std::move(fn->returnType);
        expr->body = std::move(fn->body);
        expr->strict = fn->strict;
        expr->isGenerator = fn->isGenerator;
        expr->isAsync = fn->isAsync;
        auto decl = std::make_unique<VarDecl>();
        decl->span = fn->span;
        decl->isVar = true;
        decl->name = fn->name;
        decl->init = std::move(expr);
        hoisted.push_back(std::move(decl));
        s.reset();
    }
    std::vector<StmtPtr> rest;
    rest.reserve(body.size());
    for (auto& s : body) {
        if (s) rest.push_back(std::move(s));
    }
    body = std::move(hoisted);
    for (auto& s : rest) body.push_back(std::move(s));
}

}  // namespace bronze
