#include "check/js_facts.h"

#include "ast/queries.h"
#include "ast/query_walk.h"
#include "check/prove_js_il_find.h"

#include <cmath>
#include <optional>

namespace bronze::check::js_compare {

namespace {

class Numbers final : public ast::detail::IdentVisitor {
public:
    explicit Numbers(SourceFacts& facts) : out_(facts.numbers), named_(facts.named), forwards_(facts.forwards) {}
    bool cacheableIdentWalk() const noexcept override { return false; }
    using ast::detail::IdentVisitor::visit;
    void visit(const ast::VarDecl& v) override {
        if (dynamic_cast<const ast::FunctionExpr*>(v.init.get())) named_[v.init.get()] = v.name;
        if (v.isConst && !v.pattern && v.init) {
            if (const auto n = of(*v.init)) {
                out_[v.name].insert(*n);
                last_[v.name] = *n;
            }
        }
        ast::detail::IdentVisitor::visit(v);
    }
    void visit(const ast::ObjectLit& o) override {
        for (const ast::ObjectProp& p : o.props) {
            const auto* f = dynamic_cast<const ast::FunctionExpr*>(p.value.get());
            if (p.accessor != ast::AccessorKind::Getter || p.computed() || !f || f->body.size() != 1) continue;
            const auto* r = dynamic_cast<const ast::ReturnStmt*>(f->body[0].get());
            const auto* m = r ? dynamic_cast<const ast::MemberAccess*>(r->value.get()) : nullptr;
            if (m && !m->isPrivate && dynamic_cast<const ast::ThisExpr*>(m->object.get())) forwards_.insert({p.key, m->property});
        }
        ast::detail::IdentVisitor::visit(o);
    }

private:
    std::optional<double> of(const ast::Expr& e) const {
        if (const auto* n = dynamic_cast<const ast::NumberLit*>(&e)) return n->value;
        if (const auto* n = dynamic_cast<const ast::Ident*>(&e)) {
            const auto at = last_.find(n->name);
            return at == last_.end() ? std::nullopt : std::optional(at->second);
        }
        if (const auto* u = dynamic_cast<const ast::Unary*>(&e); u && u->op == ast::UnaryOp::Negate) {
            const auto n = of(*u->operand);
            return n ? std::optional(-*n) : std::nullopt;
        }
        const auto* b = dynamic_cast<const ast::Binary*>(&e);
        if (!b) return std::nullopt;
        const auto x = of(*b->lhs), y = of(*b->rhs);
        if (!x || !y) return std::nullopt;
        switch (b->op) {
            case ast::BinaryOp::Add: return *x + *y;
            case ast::BinaryOp::Sub: return *x - *y;
            case ast::BinaryOp::Mul: return *x * *y;
            case ast::BinaryOp::Div: return *x / *y;
            case ast::BinaryOp::Mod: return std::fmod(*x, *y);
            default: return std::nullopt;
        }
    }
    std::map<std::string, std::set<double>>& out_;
    std::map<const ast::Node*, std::string>& named_;
    std::set<std::pair<std::string, std::string>>& forwards_;
    std::map<std::string, double> last_;
};

// Which classes each function is in, for its private names. A class's heritage is outside of it.
class Classes final : public ast::detail::IdentVisitor {
public:
    explicit Classes(SourceFacts& facts) : out_(facts.classes) {}
    bool cacheableIdentWalk() const noexcept override { return false; }
    void mention(const std::string&) override {}
    using ast::detail::IdentVisitor::visit;
    void visit(const ast::FunctionExpr& f) override {
        out_[&f] = around_;
        ast::detail::IdentVisitor::visit(f);
    }
    void visit(const ast::FunctionDecl& f) override {
        out_[&f] = around_;
        ast::detail::IdentVisitor::visit(f);
    }
    void visit(const ast::ClassDecl& c) override { in(c); }
    void visit(const ast::ClassExpr& c) override { in(c); }

private:
    template <class Class>
    void in(const Class& c) {
        out_[&c] = around_;
        if (c.superClass) c.superClass->accept(*this);
        around_.push_back(&c.methods);
        for (const ast::ClassMethod& m : c.methods) {
            if (m.keyExpr) m.keyExpr->accept(*this);
            if (m.fn) m.fn->accept(*this);
            if (m.init) m.init->accept(*this);
        }
        around_.pop_back();
    }
    std::map<const ast::Node*, std::vector<const std::vector<ast::ClassMethod>*>>& out_;
    std::vector<const std::vector<ast::ClassMethod>*> around_;
};

}  // namespace

SourceFacts factsOf(const ast::Module& source) {
    SourceFacts f;
    const js_il_detail::InnerBindings inner = js_il_detail::innerBindings(source);
    f.bound.insert(inner.names.begin(), inner.names.end());
    Numbers numbers(f);
    Classes classes(f);
    for (const ast::StmtPtr& s : source.body) {
        if (!s) continue;
        s->accept(numbers);
        s->accept(classes);
        if (const auto* d = dynamic_cast<const ast::FunctionDecl*>(s.get())) f.bound.insert(d->name);
        if (const auto* d = dynamic_cast<const ast::ClassDecl*>(s.get())) f.bound.insert(d->name);
    }
    f.consoleKept = !ast::mayReplaceConsole(source);
    return f;
}

}  // namespace bronze::check::js_compare
