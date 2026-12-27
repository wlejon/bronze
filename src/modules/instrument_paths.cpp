#include "modules/instrument_paths.h"

#include <algorithm>
#include <cmath>

#include "ast/ast.h"
#include "ast/query_walk.h"

namespace bronze::modules {

namespace {

constexpr size_t kMaxPaths = 24;

// The path an expression is, or "" when it is not one.
std::string pathText(const ast::Expr* e, const std::function<bool(const std::string&)>& known) {
    if (const auto* id = ast::exactAs<const ast::Ident*>(e)) {
        return isPlainIdentifier(id->name) && known(id->name) ? id->name : std::string();
    }
    if (ast::exactAs<const ast::ThisExpr*>(e)) return "this";
    if (const auto* m = ast::exactAs<const ast::MemberAccess*>(e)) {
        if (m->isPrivate || !isPlainIdentifier(m->property)) return {};
        const std::string object = pathText(m->object.get(), known);
        return object.empty() ? std::string() : object + (m->optional ? "?." : ".") + m->property;
    }
    if (const auto* i = ast::exactAs<const ast::IndexAccess*>(e)) {
        const std::string object = pathText(i->object.get(), known);
        if (object.empty()) return {};
        std::string index;
        if (const auto* n = ast::exactAs<const ast::NumberLit*>(i->index.get())) {
            if (n->value < 0 || n->value > 1e9 || n->value != std::floor(n->value)) return {};
            index = std::to_string(static_cast<long long>(n->value));
        } else {
            index = pathText(i->index.get(), known);
        }
        return index.empty() ? std::string() : object + (i->optional ? "?.[" : "[") + index + "]";
    }
    return {};
}

class PathVisitor : public ast::detail::IdentVisitor {
public:
    PathVisitor(const std::function<bool(const std::string&)>& known, std::vector<std::string>& reads,
                std::vector<std::string>& writes)
        : known_(known), reads_(reads), writes_(writes) {}

    using IdentVisitor::visit;
    void mention(const std::string&) override {}
    bool cacheableIdentWalk() const noexcept override { return false; }

    void visit(const ast::Ident& i) override { addPath(reads_, pathText(&i, known_)); }
    void visit(const ast::MemberAccess& m) override {
        const std::string path = pathText(&m, known_);
        if (path.empty()) m.object->accept(*this);
        else addPath(reads_, path);
    }
    void visit(const ast::IndexAccess& i) override {
        const std::string path = pathText(&i, known_);
        if (path.empty()) i.object->accept(*this);
        else addPath(reads_, path);
        i.index->accept(*this);
    }
    void visit(const ast::Call& c) override {
        callee(c.callee.get());
        for (const auto& arg : c.args) arg->accept(*this);
    }
    void visit(const ast::NewExpr& n) override {
        callee(n.callee.get());
        for (const auto& arg : n.args) arg->accept(*this);
    }
    void visit(const ast::Unary& u) override {
        switch (u.op) {
            case ast::UnaryOp::PreInc:
            case ast::UnaryOp::PreDec:
            case ast::UnaryOp::PostInc:
            case ast::UnaryOp::PostDec:
                write(u.operand.get());
                break;
            default: break;
        }
        u.operand->accept(*this);
    }
    void visit(const ast::Binary& b) override {
        if (!ast::isAssignOp(b.op)) return IdentVisitor::visit(b);
        write(b.lhs.get());
        if (b.op == ast::BinaryOp::Assign) target(b.lhs.get());
        else b.lhs->accept(*this);
        b.rhs->accept(*this);
    }
    void visit(const ast::DestructuringAssign& d) override {
        pattern(*d.pattern);
        d.value->accept(*this);
    }
    void visit(const ast::FunctionExpr&) override {}
    void visit(const ast::ClassExpr&) override {}

private:
    void write(const ast::Expr* e) { addPath(writes_, pathText(e, known_)); }

    // `a.b.c(…)` reads `a.b`; `f(…)` reads nothing worth a column.
    void callee(const ast::Expr* e) {
        if (ast::exactAs<const ast::Ident*>(e)) return;
        if (const auto* m = ast::exactAs<const ast::MemberAccess*>(e)) {
            if (!ast::exactAs<const ast::ThisExpr*>(m->object.get())) m->object->accept(*this);
            return;
        }
        e->accept(*this);
    }

    // What evaluating the target of a plain assignment reads: `a[i] = v` reads
    // `a` and `i`, `x = v` nothing.
    void target(const ast::Expr* e) {
        if (const auto* i = ast::exactAs<const ast::IndexAccess*>(e)) i->index->accept(*this);
    }

    void pattern(const ast::BindingPattern& p) {
        for (const auto& e : p.elements) {
            if (e.target) write(e.target.get());
            else if (e.pattern) pattern(*e.pattern);
            else if (isPlainIdentifier(e.name) && known_(e.name)) addPath(writes_, e.name);
            if (e.defaultValue) e.defaultValue->accept(*this);
        }
    }

    const std::function<bool(const std::string&)>& known_;
    std::vector<std::string>& reads_;
    std::vector<std::string>& writes_;
};

}  // namespace

bool isPlainIdentifier(const std::string& name) {
    if (name.empty() || (name[0] >= '0' && name[0] <= '9')) return false;
    return std::all_of(name.begin(), name.end(), [](char ch) {
        const auto c = static_cast<unsigned char>(ch);
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
               c == '$' || c >= 0x80;
    });
}

void addPath(std::vector<std::string>& out, const std::string& path) {
    if (path.empty() || path == "this" || out.size() >= kMaxPaths) return;
    if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(path);
}

void collectPaths(const ast::Expr* expr, const std::function<bool(const std::string&)>& known,
                  std::vector<std::string>& reads, std::vector<std::string>& writes) {
    if (!expr) return;
    PathVisitor visitor(known, reads, writes);
    expr->accept(visitor);
}

}  // namespace bronze::modules
