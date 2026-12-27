#include "ast/var_assign.h"

#include <memory>
#include <unordered_set>
#include <utility>

#include "ast/mutate.h"
#include "ast/queries.h"

namespace bronze::ast {

namespace {

template <typename T>
std::unique_ptr<T> node(Span span) {
    auto n = std::make_unique<T>();
    n->span = span;
    return n;
}

ExprPtr binary(BinaryOp op, ExprPtr lhs, ExprPtr rhs, Span span) {
    auto b = node<Binary>(span);
    b->op = op;
    b->lhs = std::move(lhs);
    b->rhs = std::move(rhs);
    return b;
}

StmtPtr declaration(ExprPtr e, Span span) {
    auto s = node<ExprStmt>(span);
    s->expr = std::move(e);
    s->declares = true;
    return s;
}

class VarRewriter {
public:
    std::vector<std::string> names;  // in source order, each once

    void list(std::vector<StmtPtr>& stmts) {
        for (auto& s : stmts) stmt(s);
    }

private:
    std::unordered_set<std::string> seen_;

    void stmt(StmtPtr& s) {
        if (!s) return;
        if (auto* vd = ast::nodeAs<VarDecl*>(s.get())) {
            if (vd->isVar) s = declarator(*vd);
            return;
        }
        if (auto* b = ast::nodeAs<BlockStmt*>(s.get())) return list(b->stmts);
        if (auto* i = ast::nodeAs<IfStmt*>(s.get())) {
            list(i->thenBody);
            return list(i->elseBody);
        }
        if (auto* w = ast::nodeAs<WhileStmt*>(s.get())) return list(w->body);
        if (auto* d = ast::nodeAs<DoWhileStmt*>(s.get())) return list(d->body);
        if (auto* f = ast::nodeAs<ForStmt*>(s.get())) {
            forInit(*f);
            return list(f->body);
        }
        if (auto* f = ast::nodeAs<ForInStmt*>(s.get())) {
            head(*f);
            return list(f->body);
        }
        if (auto* f = ast::nodeAs<ForOfStmt*>(s.get())) {
            head(*f);
            return list(f->body);
        }
        if (auto* sw = ast::nodeAs<SwitchStmt*>(s.get())) {
            for (auto& c : sw->cases) list(c.body);
            return;
        }
        if (auto* l = ast::nodeAs<LabeledStmt*>(s.get())) return stmt(l->body);
        if (auto* t = ast::nodeAs<TryStmt*>(s.get())) {
            list(t->body);
            list(t->catchBody);
            return list(t->finallyBody);
        }
    }

    template <typename Loop>
    void head(Loop& loop) {
        if (!loop.isVar) return;
        loop.isVar = false;
        note(loop.name, loop.pattern.get());
    }

    void note(const std::string& name, const BindingPattern* pattern) {
        if (pattern) {
            for (auto& n : patternBoundNames(*pattern)) add(n);
        } else {
            add(name);
        }
    }
    void add(const std::string& n) {
        if (!n.empty() && seen_.insert(n).second) names.push_back(n);
    }

    // The assignment a `var` declarator is once its name is somebody else's;
    // null for one with no initializer.
    ExprPtr assignment(VarDecl& vd) {
        note(vd.name, vd.pattern.get());
        if (!vd.init) return nullptr;
        if (vd.pattern) {
            auto d = node<DestructuringAssign>(vd.span);
            d->pattern = std::move(vd.pattern);
            d->value = std::move(vd.init);
            return d;
        }
        auto target = node<Ident>(vd.span);
        target->name = vd.name;
        return binary(BinaryOp::Assign, std::move(target), std::move(vd.init), vd.span);
    }

    StmtPtr declarator(VarDecl& vd) {
        const Span span = vd.span;
        if (auto e = assignment(vd)) return declaration(std::move(e), span);
        return node<BlockStmt>(span);
    }

    // `for (var i = 0, j = n; ...)`: the header's declarators become one
    // comma expression, the single ExprStmt a ForStmt's init may be.
    void forInit(ForStmt& f) {
        bool anyVar = false;
        for (auto& s : f.init) {
            if (auto* vd = ast::nodeAs<VarDecl*>(s.get()); vd && vd->isVar) anyVar = true;
        }
        if (!anyVar) return;
        ExprPtr combined;
        Span span{};
        for (auto& s : f.init) {
            auto* vd = ast::nodeAs<VarDecl*>(s.get());
            if (!vd) continue;
            span = vd->span;
            auto e = assignment(*vd);
            if (!e) continue;
            combined = combined ? binary(BinaryOp::Comma, std::move(combined), std::move(e), span) : std::move(e);
        }
        f.init.clear();
        if (combined) f.init.push_back(declaration(std::move(combined), span));
    }
};

}  // namespace

std::vector<std::string> varsToAssignments(std::vector<StmtPtr>& stmts) {
    VarRewriter vars;
    vars.list(stmts);
    return std::move(vars.names);
}

ExprPtr declaredFunction(FunctionDecl& decl) {
    const Span span = decl.span;
    auto fn = node<FunctionExpr>(span);
    fn->params = std::move(decl.params);
    fn->returnType = std::move(decl.returnType);
    fn->body = std::move(decl.body);
    fn->strict = decl.strict;
    fn->isGenerator = decl.isGenerator;
    fn->isAsync = decl.isAsync;
    fn->kind = FunctionKind::Normal;
    auto object = node<ObjectLit>(span);
    ObjectProp prop;
    prop.key = decl.name;
    prop.value = std::move(fn);
    object->props.push_back(std::move(prop));
    auto named = node<MemberAccess>(span);
    named->object = std::move(object);
    named->property = decl.name;
    return named;
}

}  // namespace bronze::ast
