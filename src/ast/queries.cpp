// What a subtree REFERS TO: the names it reads freely, the subset of those a
// nested function reaches (and so must be able to outlive this frame), and the
// two implicit references — `this` and `arguments` — that decide whether a
// frame has to materialize either.
//
// One unit because every question here is the same walk with the same stopping
// rule: descend everywhere, and at a nested function boundary ask whether the
// name is rebound there before continuing. The sibling files answer questions
// this walk cannot: what a scope DECLARES (queries_declaration.cpp), which
// binding can be read before it is initialized (queries_tdz.cpp), and what a
// suspension has to keep alive (queries_yield.cpp).

#include "ast/queries.h"

#include <algorithm>

#include "ast/ast.h"
#include "ast/query_walk.h"

namespace bronze::ast {

using namespace detail;

namespace {
thread_local QueryCache* t_activeQueryCache = nullptr;
}  // namespace

namespace detail {
QueryCache* activeQueryCache() noexcept { return t_activeQueryCache; }
}  // namespace detail

QueryCacheScope::QueryCacheScope()
    : prev_(t_activeQueryCache), owned_(new detail::QueryCache()) {
    t_activeQueryCache = static_cast<detail::QueryCache*>(owned_);
}

QueryCacheScope::~QueryCacheScope() {
    t_activeQueryCache = static_cast<detail::QueryCache*>(prev_);
    delete static_cast<detail::QueryCache*>(owned_);
}

QueryCacheSuspend::QueryCacheSuspend() : prev_(t_activeQueryCache) {
    t_activeQueryCache = nullptr;
}

QueryCacheSuspend::~QueryCacheSuspend() {
    t_activeQueryCache = static_cast<detail::QueryCache*>(prev_);
}

namespace {

// What a class extends and its computed keys, which are code of the function
// the class is in: `this`, `arguments` and `new.target` there are that one's.
template <class Class>
void visitClassHead(const Class& c, Visitor& v) {
    if (c.superClass) c.superClass->accept(v);
    for (const auto& m : c.methods) {
        if (m.keyExpr) m.keyExpr->accept(v);
    }
}

// Finds `this` in a function body, stopping at any nested function: each binds
// its own receiver. Reuses CaptureVisitor's traversal shape, which already
// stops at function boundaries — it just records something else. Does this body
// need a receiver? An ordinary nested function has its own `this` and is not
// descended into; an ARROW does not, so its `this` is this body's and has to be
// found.
class ThisVisitor final : public CaptureVisitor {
public:
    bool found = false;
    void visit(const ThisExpr&) override { found = true; }
    // `super(...)` and `super.m()` both RUN on the current receiver, so a
    // method whose body never writes `this` still needs one. Missing this made
    // `super.describe()` in an override report `this` outside a function.
    void visit(const SuperCall& c) override {
        found = true;
        for (const auto& arg : c.args) arg->accept(*this);
    }
    void visit(const SuperMember&) override { found = true; }
    void visit(const FunctionExpr& f) override {
        if (!f.isArrow) return;
        visitParamExprs(f.params, *this);
        for (const auto& s : f.body) {
            if (s) s->accept(*this);
        }
    }
    void visit(const FunctionDecl&) override {}
    void visit(const ClassDecl& c) override { visitClassHead(c, *this); }
    void visit(const ClassExpr& c) override { visitClassHead(c, *this); }
};

// Finds what reads the function's new.target in a body, descending into
// arrows and stopping at every other function — the boundary `ThisVisitor`
// walks, for the same reason: an arrow has no new.target of its own
// (10.2.1.1 OrdinaryCallBindThis aside, 9.4.5 GetNewTarget reaches the
// enclosing function's environment). `super(...)` is a reader too, since
// 13.3.7.1 constructs the base with the new.target of the constructor it is
// written in.
class NewTargetVisitor final : public CaptureVisitor {
public:
    bool found = false;
    void visit(const NewTargetExpr&) override { found = true; }
    void visit(const SuperCall&) override { found = true; }
    void visit(const FunctionExpr& f) override {
        if (!f.isArrow) return;
        visitParamExprs(f.params, *this);
        for (const auto& s : f.body) {
            if (s) s->accept(*this);
        }
    }
    void visit(const FunctionDecl&) override {}
    void visit(const ClassDecl& c) override { visitClassHead(c, *this); }
    void visit(const ClassExpr& c) override { visitClassHead(c, *this); }
};

// Finds `arguments` in a function body, descending into ARROWS and stopping at
// every other function — the same boundary `ThisVisitor` walks, because it is
// the same rule: an arrow has no `arguments` of its own and sees the enclosing
// function's, exactly as it does for `this`.
//
// `arguments` is an ordinary Identifier, not a keyword, so the name can be
// bound — and where it is, the binding wins and no arguments object exists.
// That test is `usesArguments`'s, below: this visitor only finds mentions.
class ArgumentsVisitor final : public CaptureVisitor {
public:
    bool found = false;
    void visit(const Ident& i) override {
        if (i.name == "arguments") found = true;
    }
    void visit(const FunctionExpr& f) override {
        if (!f.isArrow) return;
        visitParamExprs(f.params, *this);
        for (const auto& s : f.body) {
            if (s) s->accept(*this);
        }
    }
    void visit(const FunctionDecl&) override {}
    void visit(const ClassDecl& c) override { visitClassHead(c, *this); }
    void visit(const ClassExpr& c) override { visitClassHead(c, *this); }
};

// Does a function body bind `name` itself, so that every reference to it
// anywhere inside resolves to that binding (or to an inner shadow of it)
// rather than reaching out to the enclosing scope?
//
// Three sources, and no more: parameters, the body's own top-level lexical and
// function declarations, and a top-level `var`. Anything declared deeper is
// deliberately not counted, in BOTH directions of the spec:
//
//   - a `let` inside an inner block covers only that block, so `{ let x; }
//     use(x)` still reaches outward and counting it would hide a real capture;
//   - a `var` inside an inner block is function-scoped by 8.6.2 and so DOES
//     cover the whole body — but bronze does not hoist one out of the block it
//     is written in, and this predicate must describe the bindings lowering
//     actually makes rather than the ones the spec describes. Claiming the
//     shadow that lowering will not create is how `for (let i…)` came to be
//     captured by a closure whose `var i` sat one block down.
//
// Erring toward "not bound" costs a diagnostic; erring the other way is a
// silently wrong capture.
bool functionBindsName(const std::vector<Param>& params, const std::vector<StmtPtr>& body,
                       const std::string& name) {
    for (const auto& p : params) {
        if (p.name == name) return true;
        if (p.pattern) {
            for (const auto& bound : patternBoundNames(*p.pattern)) {
                if (bound == name) return true;
            }
        }
    }
    for (const auto& declared : getScopeDeclarations(body)) {
        if (declared == name) return true;
    }
    for (const auto& s : body) {
        const auto* decl = ast::exactAs<const VarDecl*>(s.get());
        if (!decl || !decl->isVar) continue;
        std::vector<std::string> declared;
        appendDeclaredNames(*decl, declared);
        for (const auto& d : declared) {
            if (d == name) return true;
        }
    }
    return false;
}

bool functionFreelyReferences(const std::vector<Param>& params, const std::vector<StmtPtr>& body,
                              const std::string& name);
bool expressionFreelyReferences(const Expr& e, const std::string& name);

// Does a function nested under this node reach `name` in the scope the node
// sits in? CaptureVisitor's traversal already stops at every function
// boundary, so overriding only the boundaries turns "what could a closure
// capture" into "does a closure capture THIS name" — and the answer is no
// whenever the closure binds the name itself.
class NestedFunctionRefVisitor : public CaptureVisitor {
public:
    using CaptureVisitor::visit;
    explicit NestedFunctionRefVisitor(std::string name) : name_(std::move(name)) {}
    bool found = false;

    void visit(const FunctionExpr& f) override {
        if (functionFreelyReferences(f.params, f.body, name_)) found = true;
    }
    void visit(const FunctionDecl& f) override {
        if (functionFreelyReferences(f.params, f.body, name_)) found = true;
    }
    // `super` in a method resolves against the class's BASE, so a method body
    // reaches the base name without ever spelling it as an identifier.
    void visit(const ClassDecl& c) override { visitClass(c); }
    void visit(const ClassExpr& c) override { visitClass(c); }

protected:
    template <class Class>
    void visitClass(const Class& c) {
        if (c.superName == name_) found = true;
        if (c.superClass) c.superClass->accept(*this);
        for (const auto& m : c.methods) {
            // A computed member name is not inside a function at all, so this
            // over-approximates for the nested-function question and answers
            // the free-mention one exactly. Over-approximating "free" costs an
            // environment slot; the other direction is a wrong capture.
            if (m.keyExpr) m.keyExpr->accept(*this);
            if (m.fn && functionFreelyReferences(m.fn->params, m.fn->body, name_)) found = true;
            if (!m.init) continue;
            // An instance field's initializer is a function (15.7.10), run by
            // each construction; a static one's runs where the class is made.
            if (m.isField && !m.isStatic && expressionFreelyReferences(*m.init, name_)) found = true;
            m.init->accept(*this);
        }
    }

    std::string name_;
};

// The same, widened to the scope's OWN mentions: inside a function, a
// reference in the body counts as much as one two closures down.
//
// Over-approximates in the direction of "free": a mention inside an inner
// BLOCK that redeclares the name still counts, because `functionBindsName`
// looks only at bindings that cover the whole body. That costs a diagnostic a
// fully scope-resolved walk would not raise, and never the reverse — and the
// reverse is a silently wrong capture.
class FreeMentionVisitor final : public NestedFunctionRefVisitor {
public:
    using NestedFunctionRefVisitor::visit;
    using NestedFunctionRefVisitor::NestedFunctionRefVisitor;

    void visit(const Ident& i) override {
        if (i.name == name_) found = true;
    }
    // A destructuring assignment's TARGETS are writes of those names, which is
    // a reference like any read. CaptureVisitor walks only the pattern's
    // expressions, because for its own question a target is a declaration.
    void visit(const DestructuringAssign& d) override {
        for (const auto& bound : patternBoundNames(*d.pattern)) {
            if (bound == name_) found = true;
        }
        CaptureVisitor::visit(d);
    }
    // An ASSIGNING loop head (`for (x of xs)`, no declarator) writes the name
    // the same way; a declaring head binds a fresh one and mentions nothing.
    void visit(const ForInStmt& f) override {
        if (!f.isConst && !f.isLet && !f.isVar) noteHead(f.name, f.pattern.get());
        CaptureVisitor::visit(f);
    }
    void visit(const ForOfStmt& f) override {
        if (!f.isConst && !f.isLet && !f.isVar) noteHead(f.name, f.pattern.get());
        CaptureVisitor::visit(f);
    }

private:
    void noteHead(const std::string& name, const BindingPattern* pattern) {
        if (name == name_) found = true;
        if (!pattern) return;
        for (const auto& bound : patternBoundNames(*pattern)) {
            if (bound == name_) found = true;
        }
    }
};

bool functionFreelyReferences(const std::vector<Param>& params, const std::vector<StmtPtr>& body,
                              const std::string& name) {
    if (functionBindsName(params, body, name)) return false;
    FreeMentionVisitor v{name};
    visitParamExprs(params, v);
    for (const auto& s : body) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool expressionFreelyReferences(const Expr& e, const std::string& name) {
    FreeMentionVisitor v{name};
    e.accept(v);
    return v.found;
}

// Finds a `return <expr>;` in a function body, stopping at any nested
// function: an inner `return` returns from that function, not this one.
// Same traversal shape as ThisVisitor, recording something else again.
class ConsoleVisitor final : public detail::IdentVisitor {
public:
    bool replaces = false;
    bool cacheableIdentWalk() const noexcept override { return false; }
    using detail::IdentVisitor::visit;
    void mention(const std::string& name) override { replaces = replaces || name == "console"; }
    void visit(const StringLit& s) override { mention(s.value); }
    void visit(const Unary& u) override {
        if (u.op != UnaryOp::TypeOf || !isConsole(*u.operand)) u.operand->accept(*this);
    }
    void visit(const MemberAccess& m) override {
        mention(m.property);
        m.object->accept(*this);
    }
    void visit(const Call& c) override {
        const auto* method = exactAs<const MemberAccess*>(c.callee.get());
        if (!method || !isConsole(*method->object)) c.callee->accept(*this);
        for (const auto& arg : c.args) arg->accept(*this);
    }
    void visit(const ObjectLit& o) override {
        for (const auto& prop : o.props) mention(prop.key);
        detail::IdentVisitor::visit(o);
    }

private:
    static bool isConsole(const Expr& e) {
        const auto* name = exactAs<const Ident*>(&e);
        return name && name->name == "console";
    }
};

class ValueReturnVisitor final : public CaptureVisitor {
public:
    bool found = false;
    void visit(const ReturnStmt& r) override {
        if (r.value) found = true;
    }
    void visit(const FunctionExpr&) override {}
    void visit(const FunctionDecl&) override {}
    void visit(const ClassDecl&) override {}
    void visit(const ClassExpr&) override {}
};

}  // namespace

std::unordered_set<std::string> getCapturedNames(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return {};
    if (QueryCache* cache = activeQueryCache()) {
        if (auto it = cache->capturedStmts.find(&stmts); it != cache->capturedStmts.end()) {
            return std::unordered_set<std::string>(it->second.begin(), it->second.end());
        }
        CaptureVisitor v;
        for (const auto& s : stmts) {
            if (s) s->accept(v);
        }
        cache->capturedStmts.emplace(&stmts, std::vector<std::string>(v.captured.begin(), v.captured.end()));
        return v.captured;
    }
    CaptureVisitor v;
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.captured;
}

std::unordered_set<std::string> getReferencedNames(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return {};
    if (QueryCache* cache = activeQueryCache()) {
        if (auto it = cache->referencedStmts.find(&stmts); it != cache->referencedStmts.end()) {
            return std::unordered_set<std::string>(it->second.begin(), it->second.end());
        }
        IdentVisitor v;
        for (const auto& s : stmts) {
            if (s) s->accept(v);
        }
        cache->referencedStmts.emplace(&stmts, std::vector<std::string>(v.names.begin(), v.names.end()));
        return v.names;
    }
    IdentVisitor v;
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.names;
}

std::unordered_set<std::string> getReferencedNames(const Expr& expr) {
    IdentVisitor v;
    expr.accept(v);
    return v.names;
}

std::unordered_set<std::string> getParamReferencedNames(const std::vector<Param>& params) {
    IdentVisitor v;
    visitParamExprs(params, v);
    return v.names;
}

std::unordered_set<std::string> getParamCapturedNames(const std::vector<Param>& params) {
    CaptureVisitor v;
    visitParamExprs(params, v);
    return v.captured;
}

std::unordered_set<std::string> getCapturedNames(const std::vector<const Stmt*>& stmts) {
    CaptureVisitor v;
    for (const auto* s : stmts) {
        if (s) s->accept(v);
    }
    return v.captured;
}

bool closureCapturesLoopBinding(const ForStmt& forStmt, const std::string& name) {
    NestedFunctionRefVisitor v{name};
    // The head is walked too: `for (let i = 0, f = () => i; …)` puts a closure
    // over the loop binding in the declaration list itself.
    for (const auto& s : forStmt.init) {
        if (s) s->accept(v);
    }
    if (forStmt.condition) forStmt.condition->accept(v);
    if (forStmt.update) forStmt.update->accept(v);
    for (const auto& s : forStmt.body) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool returnsAValue(const std::vector<StmtPtr>& stmts) {
    ValueReturnVisitor v;
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.found;
}

namespace {
// ArgumentsVisitor's walk, counting the mentions and the ones that are reads
// of the length or of an element.
class ArgumentsListVisitor final : public CaptureVisitor {
public:
    size_t mentions = 0;
    size_t reads = 0;
    size_t arrowMentions = 0;
    // Mentions as the list of an `apply`, which needs the Array itself.
    size_t forwards = 0;
    bool written = false;
    static bool isArguments(const Expr* e) {
        const auto* id = ast::exactAs<const Ident*>(e);
        return id != nullptr && id->name == "arguments";
    }
    static bool isElementOf(const Expr* e) {
        if (const auto* m = ast::exactAs<const MemberAccess*>(e)) return isArguments(m->object.get());
        if (const auto* i = ast::exactAs<const IndexAccess*>(e)) return isArguments(i->object.get());
        return false;
    }
    void visit(const Ident& i) override {
        if (i.name != "arguments") return;
        ++mentions;
        if (arrowDepth_ > 0) ++arrowMentions;
    }
    void visit(const MemberAccess& m) override {
        if (isArguments(m.object.get()) && m.property == "length") ++reads;
        CaptureVisitor::visit(m);
    }
    void visit(const IndexAccess& i) override {
        if (isArguments(i.object.get())) ++reads;
        CaptureVisitor::visit(i);
    }
    void visit(const Binary& b) override {
        if (isAssignOp(b.op) && isElementOf(b.lhs.get())) written = true;
        CaptureVisitor::visit(b);
    }
    void visit(const Unary& u) override {
        const bool writes = u.op == UnaryOp::PreInc || u.op == UnaryOp::PreDec || u.op == UnaryOp::PostInc ||
                            u.op == UnaryOp::PostDec || u.op == UnaryOp::Delete;
        if (writes && isElementOf(u.operand.get())) written = true;
        CaptureVisitor::visit(u);
    }
    void visit(const Call& c) override {
        // `arguments[i](...)` calls with the object as `this`.
        if (isElementOf(c.callee.get())) written = true;
        // `f.apply(t, arguments)` hands the list on: Function.prototype.apply
        // reads its length and its elements.
        if (const auto* m = ast::exactAs<const MemberAccess*>(c.callee.get());
            m != nullptr && m->property == "apply" && !m->isPrivate && c.args.size() == 2 &&
            isArguments(c.args[1].get())) {
            ++reads;
            ++forwards;
        }
        CaptureVisitor::visit(c);
    }
    void visit(const FunctionExpr& f) override {
        if (!f.isArrow) return;
        ++arrowDepth_;
        visitParamExprs(f.params, *this);
        for (const auto& s : f.body) {
            if (s) s->accept(*this);
        }
        --arrowDepth_;
    }
    void visit(const FunctionDecl&) override {}
    void visit(const ClassDecl& c) override { visitClassHead(c, *this); }
    void visit(const ClassExpr& c) override { visitClassHead(c, *this); }

private:
    size_t arrowDepth_ = 0;
};
}  // namespace

bool readsArgumentsAsList(const std::vector<Param>& params, const std::vector<StmtPtr>& body) {
    if (!usesArguments(params, body)) return false;
    ArgumentsListVisitor v;
    visitParamExprs(params, v);
    for (const auto& s : body) {
        if (s) s->accept(v);
    }
    return !v.written && v.mentions == v.reads;
}

bool readsArgumentsInBodyOnly(const std::vector<Param>& params, const std::vector<StmtPtr>& body) {
    if (!params.empty() && params.back().isRest) return false;
    if (!usesArguments(params, body)) return false;
    ArgumentsListVisitor v;
    visitParamExprs(params, v);
    for (const auto& s : body) {
        if (s) s->accept(v);
    }
    return !v.written && v.mentions == v.reads && v.arrowMentions == 0;
}

bool forwardsArgumentsList(const std::vector<Param>& params, const std::vector<StmtPtr>& body) {
    if (!readsArgumentsInBodyOnly(params, body)) return false;
    ArgumentsListVisitor v;
    visitParamExprs(params, v);
    for (const auto& s : body) {
        if (s) s->accept(v);
    }
    return v.forwards > 0;
}

bool usesArguments(const std::vector<Param>& params, const std::vector<StmtPtr>& body) {
    // A declaration of the name wins over the arguments object, and there is
    // no object at all in that case (10.2.11 CreateMappedArgumentsObject runs
    // only when `arguments` is not already bound). Checked first, so a
    // function whose parameter is called `arguments` never grows the synthetic
    // binding that would then be a redeclaration of it.
    for (const auto& p : params) {
        if (p.pattern) {
            for (const auto& bound : patternBoundNames(*p.pattern)) {
                if (bound == "arguments") return false;
            }
        } else if (p.name == "arguments") {
            return false;
        }
    }
    for (const auto& name : getScopeDeclarations(body)) {
        if (name == "arguments") return false;
    }
    // A `var arguments` is the same binding, and starts as the object.
    ArgumentsVisitor v;
    // A parameter DEFAULT runs inside the function and appears nowhere in its
    // body, so it is scanned here for the reason `getParamReferencedNames`
    // exists.
    visitParamExprs(params, v);
    for (const auto& s : body) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool usesThis(const std::vector<Param>& params, const std::vector<StmtPtr>& stmts) {
    ThisVisitor v;
    visitParamExprs(params, v);
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool usesThis(const std::vector<Param>& params, const std::vector<const Stmt*>& stmts) {
    ThisVisitor v;
    visitParamExprs(params, v);
    for (const auto* s : stmts) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool usesThis(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return false;
    if (QueryCache* cache = activeQueryCache()) {
        if (auto it = cache->usesThisBody.find(&stmts); it != cache->usesThisBody.end()) {
            return it->second;
        }
        ThisVisitor v;
        for (const auto& s : stmts) {
            if (s) s->accept(v);
        }
        cache->usesThisBody.emplace(&stmts, v.found);
        return v.found;
    }
    ThisVisitor v;
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool usesThis(const std::vector<const Stmt*>& stmts) {
    ThisVisitor v;
    for (const auto* s : stmts) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool usesNewTarget(const std::vector<Param>& params, const std::vector<StmtPtr>& stmts) {
    if (params.empty() && stmts.empty()) return false;
    if (QueryCache* cache = activeQueryCache()) {
        QueryCache::FreeKey key{&stmts, &params, {}};
        if (auto it = cache->usesNewTargetFn.find(key); it != cache->usesNewTargetFn.end()) {
            return it->second;
        }
        NewTargetVisitor v;
        visitParamExprs(params, v);
        for (const auto& s : stmts) {
            if (s) s->accept(v);
        }
        cache->usesNewTargetFn.emplace(std::move(key), v.found);
        return v.found;
    }
    NewTargetVisitor v;
    visitParamExprs(params, v);
    for (const auto& s : stmts) {
        if (s) s->accept(v);
    }
    return v.found;
}

bool mayReplaceConsole(const Module& module) {
    ConsoleVisitor v;
    for (const auto& s : module.body) {
        if (s) s->accept(v);
    }
    return v.replaces;
}

}  // namespace bronze::ast
