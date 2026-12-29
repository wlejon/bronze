#include "ast/assigned.h"

#include <unordered_map>

#include "ast/ast.h"
#include "ast/queries.h"
#include "ast/query_walk.h"

namespace bronze::ast {
namespace {

bool hasDirectUsingDecl(const std::vector<StmtPtr>& stmts) {
    for (const auto& s : stmts) {
        if (const auto* v = ast::exactAs<const VarDecl*>(s.get())) {
            if (v->isUsing || v->isAwaitUsing) return true;
        }
    }
    return false;
}

bool hasDirectUsingDecl(const std::vector<const Stmt*>& stmts) {
    for (const auto* s : stmts) {
        if (const auto* v = ast::exactAs<const VarDecl*>(s)) {
            if (v->isUsing || v->isAwaitUsing) return true;
        }
    }
    return false;
}

// A `break` or a `continue` anywhere in the statements walked (a nested
// function's too, which only costs a slot).
class JumpFinder final : public detail::IdentVisitor {
public:
    bool found = false;
    void visit(const BreakStmt&) override { found = true; }
    void visit(const ContinueStmt&) override { found = true; }
};

// Both queries below are the same walk. `onlyInsideTry` is what separates them:
// the sizing question ("what does this loop write?") wants every name, and the
// memory question ("what cannot live in SSA?") wants only the ones a handler
// could be entered in the middle of. One traversal, because two copies of
// "which expression forms write a name" would eventually disagree, and a
// disagreement is a missing join parameter.
class AssignedVisitor final : public Visitor {
public:
    explicit AssignedVisitor(bool onlyInsideTry = false, bool deep = false,
                             bool skipDeclarations = false)
        : onlyInsideTry_(onlyInsideTry), deep_(deep), skipDeclarations_(skipDeclarations) {}

    std::unordered_set<std::string> assigned;

    void record(const std::string& name) {
        if (name.empty() || isShadowed(name)) return;
        if (!onlyInsideTry_ || exceptionPathSees(name)) assigned.insert(name);
    }
    // A `var`/`let`/`const` declaration's own initializer, which the rebind
    // question (`getDeeplyReboundNames`) leaves out when it runs once in
    // straight-line code of the owning scope: every later assignment,
    // repeated loop declaration, or duplicate declaration still records.
    void recordDeclaration(const std::string& name) {
        if (name.empty() || isShadowed(name)) return;
        if (!skipDeclarations_) {
            record(name);
            return;
        }
        if (loopDepth_ > 0 || !seenTopDecl_.insert(name).second) {
            record(name);
        }
    }

    void visit(const NumberLit&) override {}
    void visit(const BigIntLit&) override {}
    void visit(const StringLit&) override {}
    void visit(const RegExpLit&) override {}
    void visit(const TemplateLit& n) override {
        for (const auto& e : n.exprs) e->accept(*this);
    }
    void visit(const BoolLit&) override {}
    void visit(const NullLit&) override {}
    void visit(const UndefinedLit&) override {}
    void visit(const ThisExpr&) override {}
    void visit(const Ident&) override {}

    void visit(const Unary& u) override {
        if (u.op == UnaryOp::PreInc || u.op == UnaryOp::PreDec ||
            u.op == UnaryOp::PostInc || u.op == UnaryOp::PostDec) {
            if (const auto* id = ast::exactAs<const Ident*>(u.operand.get())) {
                record(id->name);
            }
        }
        u.operand->accept(*this);
    }

    void visit(const Binary& b) override {
        if (isAssignOp(b.op)) {
            if (const auto* id = ast::exactAs<const Ident*>(b.lhs.get())) {
                record(id->name);
            }
        }
        b.lhs->accept(*this);
        b.rhs->accept(*this);
    }

    void visit(const Ternary& t) override {
        t.condition->accept(*this);
        t.thenExpr->accept(*this);
        t.elseExpr->accept(*this);
    }

    void visit(const MemberAccess& m) override { m.object->accept(*this); }
    void visit(const IndexAccess& i) override {
        i.object->accept(*this);
        i.index->accept(*this);
    }

    void visit(const Call& c) override {
        c.callee->accept(*this);
        for (const auto& arg : c.args) arg->accept(*this);
    }

    void visit(const NewExpr& n) override {
        n.callee->accept(*this);
        for (const auto& arg : n.args) arg->accept(*this);
    }

    void visit(const NewTargetExpr&) override {}
    void visit(const ImportMetaExpr&) override {}

    void visit(const TaggedTemplate& t) override {
        t.tag->accept(*this);
        for (const auto& e : t.templateLit->exprs) e->accept(*this);
    }

    void visit(const ObjectLit& o) override {
        for (const auto& prop : o.props) {
            if (prop.keyExpr) prop.keyExpr->accept(*this);
            prop.value->accept(*this);
        }
    }

    void visit(const ArrayLit& a) override {
        for (const auto& elem : a.elements) {
            if (elem) elem->accept(*this);
        }
    }

    void visit(const FunctionExpr& f) override {
        // Nested function scope assignments do not affect outer local variable SSA join
        if (deep_) descendIntoFunction(f.name, f.params, f.body);
    }

    // `super(...)` WRITES the receiver: its value is the object the base
    // constructor returned, or the one it was given (13.3.7.1 BindThisValue),
    // and the derived constructor's `this` binding takes it. Recorded under
    // the keyword's own spelling, which no source binding can collide with,
    // so a loop or a `try` around the call carries the receiver like any
    // other rebound name and a hoisted read of the slot is refused.
    void visit(const SuperCall& c) override {
        record("this");
        for (const auto& arg : c.args) arg->accept(*this);
    }
    void visit(const SuperMember&) override {}
    void visit(const SpreadElement& s) override { s.argument->accept(*this); }
    // The operand is code that runs in this scope; the value the node produces
    // comes from outside it and writes nothing.
    void visit(const YieldExpr& y) override { y.argument->accept(*this); }
    void visit(const DynamicImportExpr& d) override {
        if (d.specifier) d.specifier->accept(*this);
        if (d.options) d.options->accept(*this);
    }
    // Every name a destructuring assignment's pattern binds is written by it,
    // which is exactly what sizes the SSA joins around it. A pattern that
    // contributed nothing here would leave those variables out of a loop's
    // block parameters and silently freeze them at their pre-loop values.
    void visit(const DestructuringAssign& d) override {
        for (const auto& name : patternBoundNames(*d.pattern)) record(name);
        visitPatternExprs(*d.pattern);
        d.value->accept(*this);
    }

    void visit(const ClassDecl& c) override {
        // A class body is nothing but methods, and a method's assignments
        // are its own scope's, exactly like a nested function's above.
        if (!deep_) return;
        recordDeclaration(c.name);
        descendIntoClass(c.name, c.superClass, c.methods);
    }

    void visit(const ClassExpr& c) override {
        if (!deep_) return;
        descendIntoClass(c.name, c.superClass, c.methods);
    }

    void visit(const BlockStmt& b) override {
        // A disposal is a handler of the block that declares it, so the block's
        // own declarations are outside what it protects.
        const bool hasUsing = hasDirectUsingDecl(b.stmts);
        ShadowGuard lexical(*this);
        if (scoped()) lexical.add(getLexicalDeclarations(b.stmts));
        if (hasUsing) tries_.emplace_back();
        for (const auto& s : b.stmts) s->accept(*this);
        if (hasUsing) tries_.pop_back();
    }

    void visit(const VarDecl& v) override {
        if (v.pattern) {
            for (const auto& name : patternBoundNames(*v.pattern)) recordDeclaration(name);
            visitPatternExprs(*v.pattern);
        } else {
            recordDeclaration(v.name);
        }
        if (v.init) v.init->accept(*this);
    }

    void visit(const ReturnStmt& r) override {
        if (r.value) r.value->accept(*this);
    }

    void visit(const ExprStmt& e) override {
        e.expr->accept(*this);
    }

    void visit(const IfStmt& i) override {
        i.condition->accept(*this);
        {
            ShadowGuard lexical(*this);
            if (scoped()) lexical.add(getLexicalDeclarations(i.thenBody));
            for (const auto& s : i.thenBody) s->accept(*this);
        }
        {
            ShadowGuard lexical(*this);
            if (scoped()) lexical.add(getLexicalDeclarations(i.elseBody));
            for (const auto& s : i.elseBody) s->accept(*this);
        }
    }

    void visit(const WhileStmt& w) override {
        ++loopDepth_;
        w.condition->accept(*this);
        {
            ShadowGuard lexical(*this);
            if (scoped()) lexical.add(getLexicalDeclarations(w.body));
            for (const auto& s : w.body) s->accept(*this);
        }
        --loopDepth_;
    }

    void visit(const DoWhileStmt& d) override {
        ++loopDepth_;
        {
            ShadowGuard lexical(*this);
            if (scoped()) lexical.add(getLexicalDeclarations(d.body));
            for (const auto& s : d.body) s->accept(*this);
        }
        d.condition->accept(*this);
        --loopDepth_;
    }

    void visit(const ForStmt& f) override {
        const bool hasUsing = hasDirectUsingDecl(f.init);
        ShadowGuard initLex(*this);
        if (scoped()) initLex.add(getLexicalDeclarations(f.init));
        if (hasUsing) tries_.emplace_back();
        for (const auto& s : f.init) s->accept(*this);
        ++loopDepth_;
        if (f.condition) f.condition->accept(*this);
        if (f.update) f.update->accept(*this);
        {
            ShadowGuard bodyLex(*this);
            if (scoped()) bodyLex.add(getLexicalDeclarations(f.body));
            for (const auto& s : f.body) s->accept(*this);
        }
        --loopDepth_;
        if (hasUsing) tries_.pop_back();
    }

    void visit(const BreakStmt&) override {}
    void visit(const ContinueStmt&) override {}
    void visit(const DebuggerStmt&) override {}
    // A switch writes from three places — the discriminant, the case
    // expressions and the case bodies — and every one of them runs where the
    // switch is written. A variable left out here would be missing from the
    // block parameters of every case body block and silently frozen at its
    // pre-switch value on the fall-through edges.
    void visit(const SwitchStmt& s) override {
        if (s.discriminant) s.discriminant->accept(*this);
        ShadowGuard switchLex(*this);
        if (scoped()) {
            for (const auto& c : s.cases) switchLex.add(getScopeDeclarations(c.body));
        }
        for (const auto& c : s.cases) {
            if (c.test) c.test->accept(*this);
            for (const auto& stmt : c.body) stmt->accept(*this);
        }
    }
    void visit(const LabeledStmt& l) override {
        if (l.body) l.body->accept(*this);
    }
    // A head that assigns existing bindings writes them each iteration, and
    // so does a `var` head: its binding is the function's, read after the
    // loop, so the loop's joins must carry it. A `let`/`const` head is a
    // fresh binding in the body's scope and writes nothing outside it.
    void recordLoopHead(const std::string& name, const BindingPattern* pattern, bool isConst,
                        bool isLet, bool isVar) {
        if (isConst || isLet) return;
        auto write = [&](const std::string& n) { isVar ? recordDeclaration(n) : record(n); };
        if (!name.empty()) write(name);
        if (pattern) {
            for (const auto& n : patternBoundNames(*pattern)) write(n);
        }
    }
    void visit(const ForInStmt& f) override {
        if (f.object) f.object->accept(*this);
        ++loopDepth_;
        recordLoopHead(f.name, f.pattern.get(), f.isConst, f.isLet, f.isVar);
        ShadowGuard headLex(*this);
        if (scoped() && (f.isLet || f.isConst)) {
            headLex.add(f.name);
            if (f.pattern) headLex.add(patternBoundNames(*f.pattern));
        }
        if (f.pattern) visitPatternExprs(*f.pattern);
        {
            ShadowGuard bodyLex(*this);
            if (scoped()) bodyLex.add(getLexicalDeclarations(f.body));
            for (const auto& s : f.body) s->accept(*this);
        }
        --loopDepth_;
    }
    void visit(const ForOfStmt& f) override {
        if (f.iterable) f.iterable->accept(*this);
        const bool hasUsing = f.isUsing || f.isAwaitUsing || hasDirectUsingDecl(f.body);
        ++loopDepth_;
        ShadowGuard headLex(*this);
        if (scoped() && (f.isLet || f.isConst)) {
            headLex.add(f.name);
            if (f.pattern) headLex.add(patternBoundNames(*f.pattern));
        }
        if (hasUsing) tries_.emplace_back();
        recordLoopHead(f.name, f.pattern.get(), f.isConst, f.isLet, f.isVar);
        if (f.pattern) visitPatternExprs(*f.pattern);
        {
            ShadowGuard bodyLex(*this);
            if (scoped()) bodyLex.add(getLexicalDeclarations(f.body));
            for (const auto& s : f.body) s->accept(*this);
        }
        --loopDepth_;
        if (hasUsing) tries_.pop_back();
    }
    // All three parts run where the statement is written, and the catch
    // parameter is a binding this statement introduces — so every name it
    // binds is written here, exactly as a for-of head's names are.
    void visit(const TryStmt& t) override {
        TryFrame frame;
        if (onlyInsideTry_ && catchAlwaysLeaves(t) && !t.catchPattern) {
            frame.readsAll = false;
            frame.reads = getReferencedNames(t.catchBody);
        }
        tries_.push_back(std::move(frame));
        {
            ShadowGuard bodyLex(*this);
            if (scoped()) bodyLex.add(getLexicalDeclarations(t.body));
            for (const auto& s : t.body) s->accept(*this);
        }
        {
            ShadowGuard catchLex(*this);
            if (t.hasCatchParam) {
                if (scoped()) {
                    if (t.catchPattern) {
                        catchLex.add(patternBoundNames(*t.catchPattern));
                    } else {
                        catchLex.add(t.catchName);
                    }
                    if (t.catchPattern) visitPatternExprs(*t.catchPattern);
                } else {
                    if (t.catchPattern) {
                        for (const auto& name : patternBoundNames(*t.catchPattern)) record(name);
                        visitPatternExprs(*t.catchPattern);
                    } else {
                        record(t.catchName);
                    }
                }
            }
            if (scoped()) catchLex.add(getLexicalDeclarations(t.catchBody));
            for (const auto& s : t.catchBody) s->accept(*this);
        }
        {
            ShadowGuard finallyLex(*this);
            if (scoped()) finallyLex.add(getLexicalDeclarations(t.finallyBody));
            for (const auto& s : t.finallyBody) s->accept(*this);
        }
        tries_.pop_back();
    }
    void visit(const ThrowStmt& t) override {
        if (t.value) t.value->accept(*this);
    }
    // A declaration's own name is NOT recorded even in deep mode: being
    // declared is not being rebound, and the declaration is the very fact a
    // deep consumer is trying to make a claim about.
    void visit(const FunctionDecl& f) override {
        if (deep_) descendIntoFunction(/*ownName=*/"", f.params, f.body);
    }
    void visit(const Module&) override {}

private:
    class ShadowGuard {
    public:
        explicit ShadowGuard(AssignedVisitor& v) : v_(v) {}
        ~ShadowGuard() {
            for (const std::string& n : added_) {
                if (v_.onlyInsideTry_) {
                    v_.declaredAt_[n].pop_back();
                    continue;
                }
                auto it = v_.shadowCount_.find(n);
                if (it != v_.shadowCount_.end() && --it->second == 0) {
                    v_.shadowCount_.erase(it);
                }
            }
        }
        void add(const std::string& name) {
            if (name.empty()) return;
            if (v_.onlyInsideTry_) {
                v_.declaredAt_[name].push_back(v_.tries_.size());
            } else {
                ++v_.shadowCount_[name];
            }
            added_.push_back(name);
        }
        void add(const std::vector<std::string>& names) {
            for (const std::string& n : names) add(n);
        }

    private:
        AssignedVisitor& v_;
        std::vector<std::string> added_;
    };

    bool isShadowed(const std::string& name) const {
        return deep_ && !name.empty() && shadowCount_.find(name) != shadowCount_.end();
    }

    const bool onlyInsideTry_;
    const bool deep_ = false;
    const bool skipDeclarations_ = false;
    // The `try` statements around the node being visited, innermost last, and
    // which names each one's exception path reads.
    struct TryFrame {
        bool readsAll = true;
        std::unordered_set<std::string> reads;
    };
    std::vector<TryFrame> tries_;
    // For `onlyInsideTry`: how many of those were open where each lexical
    // binding in scope was declared, innermost last. Those declared outside
    // every `try` are not listed.
    std::unordered_map<std::string, std::vector<size_t>> declaredAt_;

    // Whether lexical scopes are being kept: for shadowing, or for what a
    // `try` holds.
    bool scoped() const { return deep_ || (onlyInsideTry_ && !tries_.empty()); }

    bool exceptionPathSees(const std::string& name) const {
        size_t outside = 0;
        if (auto it = declaredAt_.find(name); it != declaredAt_.end() && !it->second.empty()) {
            outside = it->second.back();
        }
        for (size_t i = outside; i < tries_.size(); ++i) {
            // `this` is written by `super()` and read without being named.
            if (tries_[i].readsAll || name == "this" || tries_[i].reads.contains(name)) return true;
        }
        return false;
    }

    int loopDepth_ = 0;
    std::unordered_map<std::string, uint32_t> shadowCount_;
    std::unordered_set<std::string> seenTopDecl_;

    // A nested function's own bindings (its function-expression name,
    // parameter names, and body var/lexical declarations) shadow any outer
    // binding of the same name for the scope they cover.
    void descendIntoFunction(const std::string& ownName, const std::vector<Param>& params,
                             const std::vector<StmtPtr>& body) {
        if (deep_ && !onlyInsideTry_) {
            if (detail::QueryCache* cache = detail::activeQueryCache()) {
                detail::QueryCache::FreeKey key{&body, &params, ownName};
                if (auto it = cache->deepAssignedFn.find(key); it != cache->deepAssignedFn.end()) {
                    for (const std::string& n : it->second) record(n);
                    return;
                }
                AssignedVisitor sub(/*onlyInsideTry=*/false, /*deep=*/true, /*skipDeclarations=*/false);
                sub.descendIntoFunctionUncached(ownName, params, body);
                std::vector<std::string> vec(sub.assigned.begin(), sub.assigned.end());
                auto [ins, _] = cache->deepAssignedFn.emplace(std::move(key), std::move(vec));
                for (const std::string& n : ins->second) record(n);
                return;
            }
        }
        descendIntoFunctionUncached(ownName, params, body);
    }

    void descendIntoFunctionUncached(const std::string& ownName, const std::vector<Param>& params,
                                     const std::vector<StmtPtr>& body) {
        ShadowGuard paramGuard(*this);
        paramGuard.add(ownName);
        for (const auto& p : params) {
            paramGuard.add(p.name);
            if (p.pattern) paramGuard.add(patternBoundNames(*p.pattern));
        }
        for (const auto& p : params) {
            if (p.pattern) visitPatternExprs(*p.pattern);
            if (p.defaultValue) p.defaultValue->accept(*this);
        }
        ShadowGuard bodyGuard(*this);
        bodyGuard.add(getHoistedVarDeclarations(body));
        bodyGuard.add(getScopeDeclarations(body));
        const int savedLoopDepth = loopDepth_;
        loopDepth_ = 0;
        for (const auto& s : body) {
            if (s) s->accept(*this);
        }
        loopDepth_ = savedLoopDepth;
    }

    void descendIntoClass(const std::string& className, const ExprPtr& superClass,
                          const std::vector<ClassMethod>& methods) {
        if (superClass) superClass->accept(*this);
        ShadowGuard classGuard(*this);
        if (scoped()) classGuard.add(className);
        for (const auto& m : methods) {
            if (m.keyExpr) m.keyExpr->accept(*this);
            if (m.init) m.init->accept(*this);
            if (m.fn) descendIntoFunction(/*ownName=*/"", m.fn->params, m.fn->body);
        }
    }

    // A pattern's own expressions — computed keys and defaults — can assign
    // too, and they run in this scope.
    void visitPatternExprs(const BindingPattern& pattern) {
        for (const auto& elem : pattern.elements) {
            if (elem.keyExpr) elem.keyExpr->accept(*this);
            if (elem.target) elem.target->accept(*this);
            if (elem.defaultValue) elem.defaultValue->accept(*this);
            if (elem.pattern) visitPatternExprs(*elem.pattern);
        }
    }
};

}  // namespace

std::unordered_set<std::string> getAssignedNames(const Node& node) {
    AssignedVisitor v;
    node.accept(v);
    return v.assigned;
}

std::unordered_set<std::string> getAssignedNames(const std::vector<StmtPtr>& stmts) {
    AssignedVisitor v;
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

bool catchAlwaysLeaves(const TryStmt& t) {
    if (t.hasFinally || !t.hasCatch || t.catchBody.empty()) return false;
    const Stmt* last = t.catchBody.back().get();
    if (!ast::exactAs<const ReturnStmt*>(last) && !ast::exactAs<const ThrowStmt*>(last)) return false;
    JumpFinder jumps;
    for (const auto& s : t.catchBody) s->accept(jumps);
    return !jumps.found;
}

std::unordered_set<std::string> getTryAssignedNames(const std::vector<StmtPtr>& stmts) {
    AssignedVisitor v{/*onlyInsideTry=*/!hasDirectUsingDecl(stmts)};
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

std::unordered_set<std::string> getTryAssignedNames(const std::vector<const Stmt*>& stmts) {
    AssignedVisitor v{/*onlyInsideTry=*/!hasDirectUsingDecl(stmts)};
    for (const auto* s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

std::unordered_set<std::string> getDeeplyAssignedNames(const Node& node) {
    AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true};
    node.accept(v);
    return v.assigned;
}

std::unordered_set<std::string> getDeeplyAssignedNames(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return {};
    if (detail::QueryCache* cache = detail::activeQueryCache()) {
        if (auto it = cache->deepAssignedStmts.find(&stmts); it != cache->deepAssignedStmts.end()) {
            return std::unordered_set<std::string>(it->second.begin(), it->second.end());
        }
        AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true};
        for (const auto& s : stmts) {
            if (s) s->accept(v);
        }
        cache->deepAssignedStmts.emplace(&stmts, std::vector<std::string>(v.assigned.begin(), v.assigned.end()));
        return v.assigned;
    }
    AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true};
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

std::unordered_set<std::string> getDeeplyAssignedNames(const std::vector<const Stmt*>& stmts) {
    AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true};
    for (const auto* s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

std::unordered_set<std::string> getDeeplyReboundNames(const Node& node) {
    AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true, /*skipDeclarations=*/true};
    node.accept(v);
    return v.assigned;
}

std::unordered_set<std::string> getDeeplyReboundNames(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return {};
    if (detail::QueryCache* cache = detail::activeQueryCache()) {
        if (auto it = cache->deepReboundStmts.find(&stmts); it != cache->deepReboundStmts.end()) {
            return std::unordered_set<std::string>(it->second.begin(), it->second.end());
        }
        AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true, /*skipDeclarations=*/true};
        for (const auto& s : stmts) {
            if (s) s->accept(v);
        }
        cache->deepReboundStmts.emplace(&stmts, std::vector<std::string>(v.assigned.begin(), v.assigned.end()));
        return v.assigned;
    }
    AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true, /*skipDeclarations=*/true};
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

std::unordered_set<std::string> getDeeplyReboundNames(const std::vector<const Stmt*>& stmts) {
    AssignedVisitor v{/*onlyInsideTry=*/false, /*deep=*/true, /*skipDeclarations=*/true};
    for (const auto* s : stmts) {
        if (s) s->accept(v);
    }
    return v.assigned;
}

}  // namespace bronze::ast
