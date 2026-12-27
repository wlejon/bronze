// What a scope DECLARES: the names a statement list binds directly, the `var`s
// it hoists out of every block under it, and the lexical half of the first.
//
// One analysis and so one unit. The rule that makes it its own is the depth each
// question stops at: a `let` belongs to the list that spells it, a `var` belongs
// to the enclosing FUNCTION however deeply it is written (ECMA-262 8.6.2), and
// nothing at all crosses a nested function boundary. Three depths, one walk.


#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "ast/queries.h"

#include "ast/ast.h"
#include "ast/query_walk.h"

namespace bronze::ast {

using namespace detail;

namespace {

void collectHoistedVars(const std::vector<StmtPtr>& stmts, std::vector<std::string>& out);

// A `for (var k in/of ...)` head declares the function's `k` (ECMA-262
// 14.7.5.2 VarDeclaredNames), read after the loop like any other `var`.
void appendLoopHeadNames(const std::string& name, const BindingPattern* pattern,
                         std::vector<std::string>& out) {
    if (pattern) {
        for (auto& n : patternBoundNames(*pattern)) out.push_back(std::move(n));
    } else if (!name.empty()) {
        out.push_back(name);
    }
}

void collectHoistedVarsIn(const Stmt& stmt, std::vector<std::string>& out) {
    if (const auto* v = ast::exactAs<const VarDecl*>(&stmt)) {
        if (v->isVar) appendDeclaredNames(*v, out);
        return;
    }
    if (const auto* b = ast::exactAs<const BlockStmt*>(&stmt)) {
        collectHoistedVars(b->stmts, out);
        return;
    }
    if (const auto* i = ast::exactAs<const IfStmt*>(&stmt)) {
        collectHoistedVars(i->thenBody, out);
        collectHoistedVars(i->elseBody, out);
        return;
    }
    if (const auto* w = ast::exactAs<const WhileStmt*>(&stmt)) {
        collectHoistedVars(w->body, out);
        return;
    }
    if (const auto* d = ast::exactAs<const DoWhileStmt*>(&stmt)) {
        collectHoistedVars(d->body, out);
        return;
    }
    if (const auto* f = ast::exactAs<const ForStmt*>(&stmt)) {
        collectHoistedVars(f->init, out);
        collectHoistedVars(f->body, out);
        return;
    }
    if (const auto* fo = ast::exactAs<const ForOfStmt*>(&stmt)) {
        if (fo->isVar) appendLoopHeadNames(fo->name, fo->pattern.get(), out);
        collectHoistedVars(fo->body, out);
        return;
    }
    // A `var` in a switch case is the function's, exactly like a `var` in an
    // if-branch: the case clause is not a scope of its own, and only the
    // switch BODY is a block (ECMA-262 14.12.2). A switch missing from this
    // walk left `var m` inside a case with no function-level binding, so the
    // name read `undefined variable` after the switch.
    if (const auto* sw = ast::exactAs<const SwitchStmt*>(&stmt)) {
        for (const auto& c : sw->cases) collectHoistedVars(c.body, out);
        return;
    }
    if (const auto* fi = ast::exactAs<const ForInStmt*>(&stmt)) {
        if (fi->isVar) appendLoopHeadNames(fi->name, fi->pattern.get(), out);
        collectHoistedVars(fi->body, out);
        return;
    }
    if (const auto* lb = ast::exactAs<const LabeledStmt*>(&stmt)) {
        if (lb->body) collectHoistedVarsIn(*lb->body, out);
        return;
    }
    // None of a try statement's three parts is a function boundary, so a
    // `var` in any of them is this function's. The catch PARAMETER is not one
    // of them: 14.15.2 gives it its own declarative environment, and it is a
    // lexical binding whatever the body does with it.
    if (const auto* tr = ast::exactAs<const TryStmt*>(&stmt)) {
        collectHoistedVars(tr->body, out);
        collectHoistedVars(tr->catchBody, out);
        collectHoistedVars(tr->finallyBody, out);
        return;
    }
    // A nested function's `var`s belong to that function, not this one.
}

void collectHoistedVars(const std::vector<StmtPtr>& stmts, std::vector<std::string>& out) {
    for (const auto& s : stmts) {
        if (s) collectHoistedVarsIn(*s, out);
    }
}
}  // namespace

std::vector<std::string> getScopeDeclarations(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return {};
    if (QueryCache* cache = activeQueryCache()) {
        if (auto it = cache->scopeDecls.find(&stmts); it != cache->scopeDecls.end()) {
            return it->second;
        }
    }
    std::vector<std::string> names;
    for (const auto& s : stmts) {
        if (!s) continue;
        if (const auto* v = ast::exactAs<const VarDecl*>(s.get())) {
            if (!v->isVar) appendDeclaredNames(*v, names);
        } else if (const auto* f = ast::exactAs<const FunctionDecl*>(s.get())) {
            names.push_back(f->name);
        } else if (const auto* c = ast::exactAs<const ClassDecl*>(s.get())) {
            names.push_back(c->name);
        }
    }
    if (QueryCache* cache = activeQueryCache()) {
        cache->scopeDecls.emplace(&stmts, names);
    }
    return names;
}

std::vector<std::string> getHoistedVarDeclarations(const std::vector<StmtPtr>& stmts) {
    if (stmts.empty()) return {};
    if (QueryCache* cache = activeQueryCache()) {
        if (auto it = cache->hoistedVars.find(&stmts); it != cache->hoistedVars.end()) {
            return it->second;
        }
    }
    std::vector<std::string> names;
    collectHoistedVars(stmts, names);
    if (QueryCache* cache = activeQueryCache()) {
        cache->hoistedVars.emplace(&stmts, names);
    }
    return names;
}

std::vector<std::string> getLexicalDeclarations(const std::vector<StmtPtr>& stmts) {
    std::vector<std::string> names;
    for (const auto& s : stmts) {
        if (s) appendLexicalNames(*s, names);
    }
    return names;
}

std::vector<std::string> getConstDeclarations(const std::vector<StmtPtr>& stmts) {
    std::vector<std::string> names;
    for (const auto& s : stmts) {
        if (s) appendConstNames(*s, names);
    }
    return names;
}

std::vector<std::string> getConstDeclarations(const std::vector<const Stmt*>& stmts) {
    std::vector<std::string> names;
    for (const auto* s : stmts) {
        if (s) appendConstNames(*s, names);
    }
    return names;
}

std::vector<std::string> getLexicalDeclarations(const std::vector<const Stmt*>& stmts) {
    std::vector<std::string> names;
    for (const auto* s : stmts) {
        if (s) appendLexicalNames(*s, names);
    }
    return names;
}

namespace {

// An initializer that runs no user code at all: a literal. Stage E3's whole
// rule, kept as the fallback for a scope the widening below refuses.
bool inertInitializer(const Expr& e) {
    return ast::exactAs<const NumberLit*>(&e) != nullptr ||
           ast::exactAs<const StringLit*>(&e) != nullptr ||
           ast::exactAs<const BoolLit*>(&e) != nullptr ||
           ast::exactAs<const NullLit*>(&e) != nullptr ||
           ast::exactAs<const UndefinedLit*>(&e) != nullptr ||
           ast::exactAs<const BigIntLit*>(&e) != nullptr ||
           ast::exactAs<const RegExpLit*>(&e) != nullptr ||
           (ast::exactAs<const TemplateLit*>(&e) != nullptr &&
            static_cast<const TemplateLit&>(e).exprs.empty());
}

// Every name mentioned anywhere under a node, and whether the node BUILDS a
// function or a class.
//
// A function expression written inside a prefix statement is a closure over
// this record that the statement can then enter — `(function () { return v })()`
// and `xs.forEach(x => v)` are both that. What such a closure can read of this
// record is what its body NAMES, and the walk descends into the body, so it is
// judged as any other code is: by the names under it. `xs.map(h => f(h))` in
// front of a declaration names nothing in a dead zone and delays nothing; the
// same call with a later binding in the arrow's body stops the scan. A closure
// lives on past its statement, though, and a name it mentions can come to
// hold a closure over a dead zone afterwards — which is what `mentioned` in
// definitelyAssigned is for. `buildsFunction` is still what refuses a
// parameter default and a destructuring declaration, which are not modelled.
//
// Built on IdentVisitor because the mention question has to be answered by THE
// walk that finds mentions: a form this one forgot to descend into would be a
// dropped check, which is a ReferenceError that never fires. `ast::Visitor`
// declares one PURE virtual per node kind, so that walk cannot silently skip a
// form — a new node type stops the build until someone says how to descend it.
//
// A nested `function` DECLARATION is judged the same way: IdentVisitor
// descends into its body, so every name the declaration could ever read is
// collected here and a dangerous one refuses the statement — while a
// declaration whose body names nothing dangerous has no way to read one
// either, whatever is done with the value afterwards.
// `tests/oracle/cases/dead_zone_reach_boundary.js` cases 1 and 2 are that
// argument as programs, including the two-hop form where the declaration
// reaches the binding through one of the outer list's own hoisted functions.
class ReachScan final : public detail::IdentVisitor {
public:
    bool buildsFunction = false;
    bool cacheableIdentWalk() const noexcept override { return false; }

    void walkFnCached(const std::vector<Param>& params, const std::vector<StmtPtr>& body) {
        if (detail::QueryCache* cache = detail::activeQueryCache()) {
            detail::QueryCache::FreeKey key{&body, &params, {}};
            if (auto it = cache->reachFn.find(key); it != cache->reachFn.end()) {
                names.insert(it->second.first.begin(), it->second.first.end());
                if (it->second.second) buildsFunction = true;
                return;
            }
            ReachScan sub;
            detail::visitParamExprs(params, sub);
            for (const auto& s : body) {
                if (s) s->accept(sub);
            }
            std::vector<std::string> vec(sub.names.begin(), sub.names.end());
            auto [ins, _] = cache->reachFn.emplace(std::move(key), std::make_pair(std::move(vec), sub.buildsFunction));
            names.insert(ins->second.first.begin(), ins->second.first.end());
            if (ins->second.second) buildsFunction = true;
            return;
        }
        detail::visitParamExprs(params, *this);
        for (const auto& s : body) {
            if (s) s->accept(*this);
        }
    }

    void visit(const FunctionExpr& f) override {
        buildsFunction = true;
        walkFnCached(f.params, f.body);
    }
    void visit(const FunctionDecl& f) override {
        mention(f.name);
        walkFnCached(f.params, f.body);
    }
    void visit(const ClassExpr& c) override {
        buildsFunction = true;
        detail::IdentVisitor::visit(c);
    }
    void visit(const ClassDecl& c) override {
        buildsFunction = true;
        detail::IdentVisitor::visit(c);
    }
};

// Does `node` mention any name in `stop`? Every name it mentions is added to
// `mentioned`.
bool reachesAnythingDangerous(const Node& node, const std::unordered_set<std::string>& stop,
                              std::unordered_set<std::string>& mentioned) {
    ReachScan scan;
    node.accept(scan);
    bool dangerous = false;
    for (const auto& name : scan.names) {
        if (stop.count(name) != 0) dangerous = true;
    }
    mentioned.insert(scan.names.begin(), scan.names.end());
    return dangerous;
}

// Whether a parameter default can put a closure over this record into a
// PARAMETER. The scan below treats every name that is not a declaration of
// this list as harmless, and a parameter holding such a closure is the one way
// that is wrong — so the whole widening is refused for the scope rather than
// modelled. Null for a list that has no parameters.
bool paramDefaultsBuildFunctions(const std::vector<Param>* params) {
    if (params == nullptr) return false;
    for (const auto& p : *params) {
        ReachScan scan;
        if (p.defaultValue) p.defaultValue->accept(scan);
        if (p.pattern) detail::visitPatternExprs(p.pattern.get(), scan);
        if (scan.buildsFunction) return true;
    }
    return false;
}

inline const Stmt* rawStmtPtr(const StmtPtr& s) noexcept { return s.get(); }
inline const Stmt* rawStmtPtr(const Stmt* s) noexcept { return s; }

template <typename StmtList>
std::vector<std::string> definitelyAssigned(const StmtList& stmts,
                                            const std::vector<Param>* params) {
    size_t lastLexIdx = SIZE_MAX;
    for (size_t i = 0; i < stmts.size(); ++i) {
        const Stmt* stmt = rawStmtPtr(stmts[i]);
        if (!stmt) continue;
        if (const auto* v = ast::exactAs<const VarDecl*>(stmt)) {
            if (!v->isVar) lastLexIdx = i;
        } else if (ast::exactAs<const ClassDecl*>(stmt) != nullptr) {
            lastLexIdx = i;
        }
    }
    if (lastLexIdx == SIZE_MAX) return {};

    std::vector<std::string> names;
    const bool widen = !paramDefaultsBuildFunctions(params);

    // Everything the scan may not walk past. It starts as every hoisted
    // `function` of this list — all of them created, over this record, before
    // statement one — plus every lexical name the list declares, because a
    // mention of one before its declaration is a read in its own dead zone.
    // A name leaves the set as its declaration is passed; a function name
    // never does, and neither does one the prefix filled with a closure.
    std::unordered_set<std::string> stop;
    for (const auto& item : stmts) {
        const Stmt* stmt = rawStmtPtr(item);
        if (const auto* f = ast::exactAs<const FunctionDecl*>(stmt)) stop.insert(f->name);
    }
    for (const auto& name : getLexicalDeclarations(stmts)) stop.insert(name);
    // Every name a statement walked past mentions. A closure such a statement
    // made (or a nested declaration it holds) is still there below it, and
    // reads these names whenever it is called.
    std::unordered_set<std::string> mentioned;

    for (size_t idx = 0; idx <= lastLexIdx; ++idx) {
        const Stmt* stmt = rawStmtPtr(stmts[idx]);
        if (stmt == nullptr) continue;
        // A hoisted function declaration is instantiated for the whole scope
        // before the first statement runs (8.6.2), so it initializes nothing
        // here and delays nothing after it.
        if (ast::exactAs<const FunctionDecl*>(stmt) != nullptr) continue;
        // Nor does an export clause: 16.2.3 names bindings and evaluates
        // nothing. It is here because the module sites hand this the WHOLE
        // module body — the only way the hoisted module functions, which are
        // exactly the closures over the module record, reach the stop set.
        if (ast::exactAs<const ExportNamesDecl*>(stmt) != nullptr) continue;
        if (const auto* c = ast::exactAs<const ClassDecl*>(stmt)) {
            bool dangerous = false;
            if (c->superClass != nullptr && reachesAnythingDangerous(*c->superClass, stop, mentioned)) {
                dangerous = true;
            }
            for (const auto& m : c->methods) {
                if (m.keyExpr != nullptr && reachesAnythingDangerous(*m.keyExpr, stop, mentioned)) {
                    dangerous = true;
                    break;
                }
            }
            if (dangerous) break;
            if (!c->name.empty()) {
                names.push_back(c->name);
                stop.erase(c->name);
            }
            continue;
        }
        const auto* v = ast::exactAs<const VarDecl*>(stmt);
        const bool plainDecl = v != nullptr && !v->name.empty() && v->init != nullptr;
        // A declaration whose initializer is wholly a function expression: it
        // runs no user code, and the closure it makes goes into this binding —
        // which is what keeps the NAME in `stop` from here down.
        if (plainDecl && ast::exactAs<const FunctionExpr*>(v->init.get()) != nullptr) {
            // A `var` was never in `stop`, so a closure made above may name
            // it, and from here it would call this one, whose body nothing
            // has judged: `const o = {m: () => h()}; var h = function () {
            // return late }; o.m(); let late`.
            if (v->isVar && mentioned.count(v->name) != 0) break;
            if (!v->isVar) names.push_back(v->name);
            stop.insert(v->name);
            continue;
        }
        if (plainDecl && inertInitializer(*v->init)) {
            if (!v->isVar) names.push_back(v->name);
            stop.erase(v->name);
            continue;
        }
        // `let x;` initializes the binding to undefined (14.3.1.2) and runs
        // nothing; `var x;` does nothing at all — a hoisted function of that
        // name still holds its closure, so a `var` never leaves `stop` here.
        if (v != nullptr && !v->name.empty() && v->pattern == nullptr && v->init == nullptr) {
            if (!v->isVar) {
                names.push_back(v->name);
                stop.erase(v->name);
            }
            continue;
        }
        if (!widen) break;
        // A destructuring declaration: its initializer, defaults and computed
        // keys are code like any other, judged with every name the pattern
        // binds still in `stop` — a default reading a sibling binding of the
        // same pattern (`{a = b, b}`) can be its dead zone, and is refused
        // rather than ordered. Past it, every bound name is initialized.
        if (v != nullptr && v->pattern != nullptr && v->init != nullptr) {
            ReachScan scan;
            detail::visitPatternExprs(v->pattern.get(), scan);
            v->init->accept(scan);
            bool dangerous = scan.buildsFunction;
            for (const auto& name : scan.names) {
                if (stop.count(name) != 0) dangerous = true;
            }
            if (dangerous) break;
            if (!v->isVar) {
                for (const auto& name : patternBoundNames(*v->pattern)) {
                    names.push_back(name);
                    stop.erase(name);
                }
            }
            continue;
        }
        // A `var` is not lexical and has no dead zone, so it neither qualifies
        // nor disqualifies — but its initializer is code like any other. A
        // destructuring declaration binds no single name and is refused with
        // everything else that falls through to the break.
        if (plainDecl && !reachesAnythingDangerous(*v->init, stop, mentioned)) {
            if (!v->isVar) names.push_back(v->name);
            stop.erase(v->name);
            continue;
        }
        // Not a declaration at all. Stage E3 stopped here unconditionally; now
        // a statement that names no binding still in its dead zone, in itself
        // or in a function it builds, carries the scan on — which is what lets
        // the declarations BELOW a setup loop be proven.
        if (v == nullptr && !reachesAnythingDangerous(*stmt, stop, mentioned)) continue;
        break;
    }
    return names;
}

}  // namespace

std::vector<std::string> getDefinitelyAssignedLexicalNames(const std::vector<StmtPtr>& stmts,
                                                           const std::vector<Param>* params) {
    return definitelyAssigned(stmts, params);
}

std::vector<std::string> getDefinitelyAssignedLexicalNames(const std::vector<const Stmt*>& stmts,
                                                           const std::vector<Param>* params) {
    return definitelyAssigned(stmts, params);
}

std::vector<std::string> getScopeDeclarations(const std::vector<const Stmt*>& stmts) {
    std::vector<std::string> names;
    for (const auto* s : stmts) {
        if (!s) continue;
        if (const auto* v = ast::exactAs<const VarDecl*>(s)) {
            if (!v->isVar) appendDeclaredNames(*v, names);
        } else if (const auto* f = ast::exactAs<const FunctionDecl*>(s)) {
            names.push_back(f->name);
        } else if (const auto* c = ast::exactAs<const ClassDecl*>(s)) {
            names.push_back(c->name);
        }
    }
    return names;
}

std::vector<std::string> getHoistedVarDeclarations(const std::vector<const Stmt*>& stmts) {
    std::vector<std::string> names;
    for (const auto* s : stmts) {
        if (s) collectHoistedVarsIn(*s, names);
    }
    return names;
}

std::vector<std::string> getTopLevelVarDeclarations(const std::vector<StmtPtr>& stmts) {
    std::vector<std::string> names;
    for (const auto& s : stmts) {
        if (!s) continue;
        if (const auto* v = ast::exactAs<const VarDecl*>(s.get())) {
            if (v->isVar) appendDeclaredNames(*v, names);
        }
    }
    return names;
}

std::vector<std::string> getTopLevelVarDeclarations(const std::vector<const Stmt*>& stmts) {
    std::vector<std::string> names;
    for (const auto* s : stmts) {
        if (!s) continue;
        if (const auto* v = ast::exactAs<const VarDecl*>(s)) {
            if (v->isVar) appendDeclaredNames(*v, names);
        }
    }
    return names;
}
}  // namespace bronze::ast
