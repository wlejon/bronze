#include "parse/eval_code.h"

#include "ast/mutate.h"
#include "parse/scope_nodes.h"
#include "parse/with_scope.h"

namespace bronze::with_scope {

namespace {

using ast::nodeAs;

class EvalFinder final : public ast::Mutator {
public:
    bool found = false;

    void expr(ExprPtr& e) override {
        if (!e || found) return;
        if (const auto* c = nodeAs<ast::Call*>(e.get()); c && namesEval(*c)) found = true;
        else children(*e);
    }
    void function(ast::FunctionExpr&) override {}
    void function(ast::FunctionDecl&) override {}
};

class CallerThis final : public ast::Mutator {
public:
    CallerThis(bool direct, bool hasNewTarget, DiagnosticSink& diags)
        : direct_(direct), hasNewTarget_(hasNewTarget), diags_(diags) {}

    void expr(ExprPtr& e) override {
        if (!e) return;
        const Span span = e->span;
        if (nodeAs<ast::ThisExpr*>(e.get())) {
            e = direct_ ? call(ident(kAccess, span), span, number(kThisIndex, span)) : ident("globalThis", span);
        } else if (nodeAs<ast::NewTargetExpr*>(e.get())) {
            if (!hasNewTarget_) return diags_.error(span, "new.target expression is not allowed here");
            e = call(ident(kAccess, span), span, number(kNewTargetIndex, span));
        } else if (auto* cls = nodeAs<ast::ClassExpr*>(e.get())) {
            classBody(cls->superClass, cls->methods);
        } else {
            children(*e);
        }
    }
    void stmt(StmtPtr& s) override {
        if (!s) return;
        if (auto* cls = nodeAs<ast::ClassDecl*>(s.get())) classBody(cls->superClass, cls->methods);
        else children(*s);
    }
    void function(ast::FunctionExpr& fn) override {
        if (fn.isArrow) Mutator::function(fn);
    }
    void function(ast::FunctionDecl&) override {}

private:
    void classBody(ExprPtr& superClass, std::vector<ast::ClassMethod>& methods) {
        expr(superClass);
        for (ast::ClassMethod& m : methods) expr(m.keyExpr);
    }

    bool direct_;
    bool hasNewTarget_;
    DiagnosticSink& diags_;
};

}  // namespace

bool callsEval(std::vector<StmtPtr>& body) {
    EvalFinder finder;
    finder.list(body);
    return finder.found;
}

void takeCallersThis(std::vector<StmtPtr>& body, bool direct, bool hasNewTarget, DiagnosticSink& diags) {
    CallerThis(direct, hasNewTarget, diags).list(body);
}

}  // namespace bronze::with_scope
