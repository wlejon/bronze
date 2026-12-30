#include "check/js_facts.h"

#include "ast/queries.h"
#include "ast/query_walk.h"
#include "check/prove_js_il_find.h"

#include <cmath>
#include <optional>
#include <utility>

namespace bronze::check::js_compare {

namespace {

class Numbers final : public ast::detail::IdentVisitor {
public:
    Numbers(SourceFacts& facts, const Body& top) : out_(facts.numbers), named_(facts.named), forwards_(facts.forwards), body_(&top) { out_[body_]; }
    bool cacheableIdentWalk() const noexcept override { return false; }
    using ast::detail::IdentVisitor::visit;
    void visit(const ast::FunctionExpr& f) override { in(f); }
    void visit(const ast::FunctionDecl& f) override { in(f); }
    void visit(const ast::VarDecl& v) override {
        if (dynamic_cast<const ast::FunctionExpr*>(v.init.get())) named_[v.init.get()] = v.name;
        if (v.isConst && !v.pattern && v.init) {
            if (const auto n = of(*v.init)) {
                out_[body_].of[v.name].insert(*n);
                out_[body_].last[v.name] = *n;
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
    template <class Function>
    void in(const Function& f) {
        const Body* const outer = std::exchange(body_, &f.body);
        out_[body_].outer = outer;
        ast::detail::IdentVisitor::visit(f);
        body_ = outer;
    }
    std::optional<double> of(const ast::Expr& e) const {
        if (const auto* n = dynamic_cast<const ast::NumberLit*>(&e)) return n->value;
        if (const auto* n = dynamic_cast<const ast::Ident*>(&e)) {
            for (const Body* b = body_; b;) {
                const SourceFacts::Numbers& here = out_.at(b);
                if (const auto at = here.last.find(n->name); at != here.last.end()) return at->second;
                b = here.outer;
            }
            return std::nullopt;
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
    std::map<const Body*, SourceFacts::Numbers>& out_;
    std::map<const ast::Node*, std::string>& named_;
    std::set<std::pair<std::string, std::string>>& forwards_;
    const Body* body_;  // the function that is walked, or the top level
};

// Which classes each function is in, for its private names. A class's heritage is outside of it.
class Classes final : public ast::detail::IdentVisitor {
public:
    explicit Classes(SourceFacts& facts) : facts_(facts), out_(facts.classes) {}
    bool cacheableIdentWalk() const noexcept override { return false; }
    void mention(const std::string&) override {}
    using ast::detail::IdentVisitor::visit;
    void visit(const ast::FunctionExpr& f) override {
        out_[&f] = around_;
        const auto* const constructed = f.isArrow ? constructed_ : std::exchange(next_, nullptr);
        const auto* const was = std::exchange(constructed_, constructed);
        const auto* const wasIn = std::exchange(arrow_, f.isArrow ? &f : nullptr);
        if (arrow_ && constructed_) facts_.constructs[arrow_] = constructed_;
        ast::detail::IdentVisitor::visit(f);
        constructed_ = was;
        arrow_ = wasIn;
    }
    void visit(const ast::FunctionDecl& f) override {
        out_[&f] = around_;
        const auto* const was = std::exchange(constructed_, nullptr);
        const auto* const wasIn = std::exchange(arrow_, nullptr);
        ast::detail::IdentVisitor::visit(f);
        constructed_ = was;
        arrow_ = wasIn;
    }
    void visit(const ast::SuperCall& c) override {
        if (arrow_ && constructed_) facts_.constructedInArrows.insert(constructed_);
        ast::detail::IdentVisitor::visit(c);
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
            next_ = m.isConstructor ? &c.methods : nullptr;
            if (m.fn) m.fn->accept(*this);
            next_ = nullptr;
            const auto* const was = std::exchange(constructed_, nullptr);
            if (m.init) m.init->accept(*this);
            constructed_ = was;
        }
        around_.pop_back();
    }
    SourceFacts& facts_;
    const std::vector<ast::ClassMethod>* constructed_ = nullptr;  // the class whose constructor, or an arrow in that, this is in
    const std::vector<ast::ClassMethod>* next_ = nullptr;         // and that of the function that is visited next
    const ast::Node* arrow_ = nullptr;                            // the innermost function this is in, if that is an arrow
    std::map<const ast::Node*, std::vector<const std::vector<ast::ClassMethod>*>>& out_;
    std::vector<const std::vector<ast::ClassMethod>*> around_;
};

}  // namespace

const std::set<double>* SourceFacts::numbersAround(const Body* body, const std::string& name) const {
    for (auto at = numbers.find(body); at != numbers.end() && at->second.outer;) {
        at = numbers.find(at->second.outer);
        if (at == numbers.end()) break;
        if (const auto of = at->second.of.find(name); of != at->second.of.end()) return &of->second;
    }
    return nullptr;
}

SourceFacts factsOf(const ast::Module& source) {
    SourceFacts f;
    const js_il_detail::InnerBindings inner = js_il_detail::innerBindings(source);
    f.bound.insert(inner.names.begin(), inner.names.end());
    Numbers numbers(f, source.body);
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

bool constructorHides(const std::vector<ast::ClassMethod>& elements, bool extends) {
    std::unordered_set<std::string> bound;
    const auto add = [&](const std::vector<std::string>& names) { bound.insert(names.begin(), names.end()); };
    for (const ast::ClassMethod& m : elements) {
        if (!m.isConstructor) continue;
        // `super()` may be in any scope of it; one that extends nothing makes them before all else, in its outermost.
        if (extends) {
            bound = js_il_detail::boundIn(*m.fn);
            continue;
        }
        for (const ast::Param& p : m.fn->params) {
            bound.insert(p.name);
            if (p.pattern) add(ast::patternBoundNames(*p.pattern));
        }
        add(ast::getScopeDeclarations(m.fn->body));
        add(ast::getHoistedVarDeclarations(m.fn->body));
    }
    for (const ast::ClassMethod& m : elements) {
        if (!m.isField || m.isStatic || !m.init) continue;
        for (const std::string& n : ast::getReferencedNames(*m.init)) {
            if (bound.contains(n)) return true;
        }
    }
    return false;
}

}  // namespace bronze::check::js_compare
