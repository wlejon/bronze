#include "parse/block_functions.h"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ast/mutate.h"

namespace bronze {

namespace {

using namespace ast;

// How often each of a set of names is mentioned: read, written or bound.
class Mentions final : public Mutator {
public:
    explicit Mentions(const std::vector<BlockFunction>& functions) {
        for (const BlockFunction& f : functions) counts_.emplace(f.fn->name, 0);
    }

    size_t of(std::string_view name) const { return counts_.at(name); }

    void expr(ExprPtr& e) override {
        if (!e) return;
        if (const auto* id = nodeAs<Ident*>(e.get())) add(id->name);
        else if (const auto* cls = nodeAs<ClassExpr*>(e.get())) add(cls->superName);
        Mutator::expr(e);
    }
    void stmt(StmtPtr& s) override {
        if (!s) return;
        if (const auto* cls = nodeAs<ClassDecl*>(s.get())) add(cls->superName);
        else if (const auto* in = nodeAs<ForInStmt*>(s.get())) add(in->name);
        else if (const auto* of = nodeAs<ForOfStmt*>(s.get())) add(of->name);
        Mutator::stmt(s);
    }
    void element(PatternElement& e) override {
        add(e.name);
        Mutator::element(e);
    }

private:
    void add(std::string_view name) {
        if (const auto at = counts_.find(name); at != counts_.end()) ++at->second;
    }

    std::unordered_map<std::string_view, size_t> counts_;
};

ExprPtr nameOf(const std::string& name, Span span) {
    auto id = std::make_unique<Ident>();
    id->span = span;
    id->name = name;
    return id;
}

StmtPtr declaration(ExprPtr value, Span span) {
    auto s = std::make_unique<ExprStmt>();
    s->span = span;
    s->expr = std::move(value);
    s->declares = true;
    return s;
}

class Hoister final : public Mutator {
public:
    explicit Hoister(const std::vector<BlockFunction>& functions) {
        for (const BlockFunction& f : functions) functions_.insert(f.fn);
    }

    void module(Module& m) {
        std::vector<StmtPtr> out;
        out.reserve(m.body.size());
        size_t scriptStart = 0;
        size_t script = 0;
        const auto closeScript = [&] {
            insertVars(out, scriptStart);
            scriptStart = out.size();
        };
        for (StmtPtr& s : m.body) {
            const bool marks = script < m.scriptStrictness.size() && m.scriptStrictness[script].first == s.get();
            wrapped(s);
            out.push_back(std::move(s));
            if (marks) {
                ++script;
                closeScript();
            }
        }
        closeScript();
        m.body = std::move(out);
    }

    // A list inside a function's own: its setters are left in pending_.
    void list(std::vector<StmtPtr>& stmts) override {
        std::vector<StmtPtr> out;
        out.reserve(stmts.size());
        for (StmtPtr& s : stmts) {
            auto* fn = nodeAs<FunctionDecl*>(s.get());
            const bool hoists = fn && functions_.contains(fn);
            stmt(s);
            out.push_back(std::move(s));
            if (!hoists) continue;
            Setter setter{"*outer" + std::to_string(count_++) + "*", fn->name, fn->span};
            auto call = std::make_unique<Call>();
            call->span = fn->span;
            call->callee = nameOf(setter.name, fn->span);
            call->args.push_back(nameOf(fn->name, fn->span));
            out.push_back(declaration(std::move(call), fn->span));
            vars_.emplace_back(fn->name, fn->span);
            pending_.push_back(std::move(setter));
        }
        stmts = std::move(out);
    }

    void function(FunctionExpr& fn) override { body(fn.params, fn.body, !fn.isArrow); }
    void function(FunctionDecl& fn) override { body(fn.params, fn.body, /*hasArguments=*/true); }

private:
    struct Setter {
        std::string name;
        std::string sets;
        Span span;
    };

    // One statement of a function's or script's own list. The setters of the
    // lists inside it stand in a block around it: outside the block's binding,
    // and outside a `catch (f)`, whose `f` is not the one set.
    void wrapped(StmtPtr& s) {
        const size_t before = pending_.size();
        stmt(s);
        if (pending_.size() == before) return;
        auto block = std::make_unique<BlockStmt>();
        block->span = s->span;
        for (size_t i = before; i < pending_.size(); ++i) block->stmts.push_back(setterDecl(pending_[i]));
        pending_.resize(before);
        block->stmts.push_back(std::move(s));
        s = std::move(block);
    }

    static StmtPtr setterDecl(const Setter& setter) {
        auto assign = std::make_unique<Binary>();
        assign->span = setter.span;
        assign->op = BinaryOp::Assign;
        assign->lhs = nameOf(setter.sets, setter.span);
        assign->rhs = nameOf("*value*", setter.span);
        auto arrow = std::make_unique<FunctionExpr>();
        arrow->span = setter.span;
        arrow->isArrow = true;
        arrow->kind = FunctionKind::Arrow;
        Param value;
        value.name = "*value*";
        value.span = setter.span;
        arrow->params.push_back(std::move(value));
        arrow->body.push_back(declaration(std::move(assign), setter.span));
        auto decl = std::make_unique<VarDecl>();
        decl->span = setter.span;
        decl->isConst = true;
        decl->name = setter.name;
        decl->init = std::move(arrow);
        return decl;
    }

    void body(std::vector<Param>& parameters, std::vector<StmtPtr>& stmts, bool hasArguments) {
        auto outerVars = std::exchange(vars_, {});
        params(parameters);
        for (StmtPtr& s : stmts) wrapped(s);
        // A function has a binding of that name already.
        if (hasArguments) std::erase_if(vars_, [](const auto& var) { return var.first == "arguments"; });
        insertVars(stmts, 0);
        vars_ = std::move(outerVars);
    }

    // `var` declarations of what vars_ holds, once each, at `at`.
    void insertVars(std::vector<StmtPtr>& stmts, size_t at) {
        std::vector<StmtPtr> decls;
        std::unordered_set<std::string_view> seen;
        for (const auto& [name, span] : vars_) {
            if (!seen.insert(name).second) continue;
            auto decl = std::make_unique<VarDecl>();
            decl->span = span;
            decl->isVar = true;
            decl->name = name;
            decls.push_back(std::move(decl));
        }
        stmts.insert(stmts.begin() + static_cast<ptrdiff_t>(at), std::make_move_iterator(decls.begin()),
                     std::make_move_iterator(decls.end()));
        seen.clear();
        vars_.clear();
    }

    std::unordered_set<const FunctionDecl*> functions_;
    std::vector<Setter> pending_;
    std::vector<std::pair<std::string, Span>> vars_;  // of the function being walked
    size_t count_ = 0;
};

}  // namespace

void hoistBlockFunctions(Module& module, const std::vector<BlockFunction>& functions) {
    if (functions.empty()) return;
    Hoister(functions).module(module);
}

void keepMentionedOutside(std::vector<StmtPtr>& body, std::vector<BlockFunction>& functions) {
    if (functions.empty()) return;
    Mentions all(functions);
    all.list(body);
    std::erase_if(functions, [&](const BlockFunction& f) {
        Mentions own({f});
        own.list(const_cast<std::vector<StmtPtr>&>(*f.list));
        return own.of(f.fn->name) == all.of(f.fn->name);
    });
}

}  // namespace bronze
