// The statement half of flow analysis: the environment a statement list
// carries, what survives a merge, the loop fixpoint, and the driver that runs
// a function body to convergence. The expression type rules are the other
// half and live in flow_expr.cpp; the seam is argued in flow_analyzer.h.

#include "types/flow.h"

#include <optional>
#include <utility>

#include "ast/assigned.h"
#include "ast/queries.h"
#include "types/flow_analyzer.h"
#include "types/math_builtins.h"

namespace bronze::types {
namespace {

const char* statementLabel(const ast::Stmt& s) {
    if (const auto* v = ast::exactAs<const ast::VarDecl*>(&s)) {
        return v->isConst ? "const" : v->isVar ? "var" : "let";
    }
    if (ast::exactAs<const ast::ReturnStmt*>(&s)) return "return";
    if (ast::exactAs<const ast::ExprStmt*>(&s)) return "expr";
    if (ast::exactAs<const ast::IfStmt*>(&s)) return "if";
    if (ast::exactAs<const ast::WhileStmt*>(&s)) return "while";
    if (ast::exactAs<const ast::DoWhileStmt*>(&s)) return "do-while";
    if (ast::exactAs<const ast::ForStmt*>(&s)) return "for";
    if (ast::exactAs<const ast::BlockStmt*>(&s)) return "block";
    if (ast::exactAs<const ast::BreakStmt*>(&s)) return "break";
    if (ast::exactAs<const ast::ContinueStmt*>(&s)) return "continue";
    if (ast::exactAs<const ast::DebuggerStmt*>(&s)) return "debugger";
    if (ast::exactAs<const ast::SwitchStmt*>(&s)) return "switch";
    if (ast::exactAs<const ast::ForInStmt*>(&s)) return "for-in";
    if (ast::exactAs<const ast::ForOfStmt*>(&s)) return "for-of";
    if (ast::exactAs<const ast::LabeledStmt*>(&s)) return "label";
    if (ast::exactAs<const ast::TryStmt*>(&s)) return "try";
    if (ast::exactAs<const ast::ThrowStmt*>(&s)) return "throw";
    if (ast::exactAs<const ast::FunctionDecl*>(&s)) return "function";
    if (ast::exactAs<const ast::ClassDecl*>(&s)) return "class";
    return nullptr;
}

// A body whose last statement is a `return` cannot fall off the end.
// Anything else might, and falling off the end yields `undefined`. The
// approximation only ever widens the return type, so it is sound.
bool bodyFallsThrough(const std::vector<const ast::Stmt*>& body) {
    if (body.empty()) return true;
    return ast::exactAs<const ast::ReturnStmt*>(body.back()) == nullptr;
}

}  // namespace

// A parameter's default is CODE, evaluated in this function's scope on the
// calls that omit the argument. Skipping it would hide every call site inside
// it from the pass that widens callee signatures — the exact shape of an
// unsound proof.
void FlowAnalyzer::runParamDefaults(const std::vector<ast::Param>& params) {
    for (size_t i = 0; i < params.size(); ++i) {
        const ast::Param& param = params[i];
        if (param.defaultValue) {
            const Type t = expr(*param.defaultValue);
            // A default is one of the constructor's CALL SITES: `new Vec()`
            // binds this expression's value, not `undefined`, and a join that
            // left it out would type every math class in three.js by the
            // arguments its callers happened to pass and by nothing else.
            //
            // Evaluated with the parameters to its left already seeded from the
            // signature, so `constructor(k = 0, m = k + 1)` types `m` from
            // whatever `k` is known to hold — which is the same fixpoint value,
            // one round behind, and therefore still monotone.
            if (scope_.ctorIndex != kNoCtor) {
                auto& info = mod_.ctors.ctors()[scope_.ctorIndex];
                if (i < info.observedParams.size()) {
                    mod_.contribute(InferMemo::Contrib::CtorParam, scope_.ctorIndex,
                                    static_cast<uint32_t>(i), t);
                }
            } else if (scope_.methodIndex != kNoMethod) {
                auto& info = mod_.methods.methods()[scope_.methodIndex];
                if (i < info.observedParams.size()) {
                    mod_.contribute(InferMemo::Contrib::MethodParam, scope_.methodIndex,
                                    static_cast<uint32_t>(i), t);
                }
            }
        }
        if (param.pattern) patternDefaults(*param.pattern);
    }
}

Type FlowAnalyzer::inferredReturn(const std::vector<const ast::Stmt*>& body) const {
    Type t = returnAccum_;
    if (bodyFallsThrough(body)) t = join(t, Type::undefined());
    return t;
}

// ---- environment -------------------------------------------------------

// A name read past this body's own scope, through the cells of the functions
// enclosing it: where it resolved (1 for the parent, 0 for nowhere) and what it
// held. Noted for the memo, since that is an input to this walk that no
// argument of it carries.
std::pair<uint32_t, Type> FlowAnalyzer::outerCell(const std::string& name) const {
    uint32_t level = 1;
    std::pair<uint32_t, Type> found{0, Type::never()};
    for (const Scope* p = scope_.parent; p != nullptr; p = p->parent, ++level) {
        if (const auto it = p->cells.find(name); it != p->cells.end()) {
            found = {level, it->second};
            break;
        }
    }
    if (scope_.parent != nullptr) {
        if (InferMemo* memo = mod_.rec()) memo->noteOuterName(name, found.first, found.second);
    }
    return found;
}

Type FlowAnalyzer::lookup(const std::string& name) const {
    if (mod_.lazyModuleVars.count(name) != 0) {
        if (!suppressFnReach_) {
            if (mod_.reachedModuleVars.insert(name).second) {
                ++mod_.persistentWrites;
            }
        }
        if (!record_ && !mod_.auditSettled && mod_.walkedModuleVars.count(name) == 0) {
            if (InferMemo* memo = mod_.rec()) {
                memo->noteBinding(name, mod_.reachedModuleVars.count(name) != 0, Type::never());
            }
            return Type::never();
        }
    }
    if (const auto it = scope_.env.find(name); it != scope_.env.end()) return it->second;
    if (const auto it = scope_.cells.find(name); it != scope_.cells.end()) return it->second;
    if (const auto [level, t] = outerCell(name); level != 0) return t;
    if (const auto it = mod_.indexByName.find(name); it != mod_.indexByName.end()) {
        if (!suppressFnReach_) {
            mod_.contribute(InferMemo::Contrib::FnReached, it->second, 0, Type::never());
        }
        return Type::function(it->second);
    }
    // The module binding, which no scope chain from here reaches: a module-level
    // function's scope has no parent, and the module top level is a separate
    // body. See `ModuleContext::moduleBindings` for why the answer is an
    // identity and never a value.
    const auto it = mod_.moduleBindings.find(name);
    const bool present = it != mod_.moduleBindings.end();
    if (InferMemo* memo = mod_.rec()) {
        memo->noteBinding(name, present, present ? it->second : Type::dynamic());
    }
    if (present) {
        const Type held = it->second;
        // A module `const` whose name nothing else in the program declares is
        // the one exception to "identity, never a value": every read of the
        // name is a read of it, and a read either throws (its dead zone) or
        // sees the initializer's value, so what the table holds is a fact at
        // every read that yields one.
        if (mod_.uniqueModuleConsts.count(name) != 0) return held;
        if (held.is(TypeKind::Object) && held.shapeClass() != kNoShapeClass) {
            return Type::objectIdentityOnly(held.shapeClass());
        }
    }
    if ((name == "Infinity" || name == "NaN") && mod_.moduleScopeNames.count(name) == 0) {
        return Type::number();
    }
    return Type::dynamic();
}

bool FlowAnalyzer::resolvesToUserBinding(const std::string& name) const {
    if (scope_.env.count(name) != 0 || scope_.cells.count(name) != 0) return true;
    if (outerCell(name).first != 0) return true;
    return mod_.indexByName.count(name) != 0 || mod_.moduleScopeNames.count(name) != 0;
}

bool FlowAnalyzer::isPristineMathBase(const ast::Expr& e) const {
    if (!mod_.mathPristine) return false;
    const auto* id = ast::exactAs<const ast::Ident*>(&e);
    return id != nullptr && id->name == "Math" && !resolvesToUserBinding("Math");
}

bool FlowAnalyzer::isPristineNumberBase(const ast::Expr& e) const {
    if (!mod_.numberPristine) return false;
    const auto* id = ast::exactAs<const ast::Ident*>(&e);
    return id != nullptr && id->name == "Number" && !resolvesToUserBinding("Number");
}

bool FlowAnalyzer::mathCallReturnsNumber(const ast::Call& c) const {
    const auto* ma = ast::exactAs<const ast::MemberAccess*>(c.callee.get());
    if (ma == nullptr || ma->optional || !isPristineMathBase(*ma->object)) return false;
    return isMathMethodReturningNumber(ma->property);
}

// A module binding a module-level function can rebind, read or written in the
// module top level: the top level's flow-sensitive type for it goes stale at
// every call it makes (flow.h `reboundByModuleFns`).
bool FlowAnalyzer::staleAtTopLevel(const std::string& name) const {
    return scope_.moduleTopLevel && mod_.reboundByModuleFns.count(name) != 0 &&
           mod_.moduleScopeNames.count(name) != 0;
}

// What the top level may hold for such a name: the value it wrote, joined with
// every write the program's functions make to the binding — the table
// `assign` joins those into from inside a function, which is the whole set by
// the round that records (a write that arrives later moves the table, and the
// round loop walks again).
Type FlowAnalyzer::staleJoin(const std::string& name, Type t) const {
    const auto it = mod_.moduleBindings.find(name);
    const bool present = it != mod_.moduleBindings.end();
    if (InferMemo* memo = mod_.rec()) {
        memo->noteBinding(name, present, present ? it->second : Type::dynamic());
    }
    return present ? join(t, it->second) : t;
}

void FlowAnalyzer::declare(const std::string& name, Type t) {
    scope_.eraseSideTables(name);
    if (staleAtTopLevel(name)) t = staleJoin(name, t);
    if (scope_.isCell(name)) {
        scope_.cells[name] = join(scope_.cells[name], t);
    } else {
        scope_.env[name] = t;
    }
}

void FlowAnalyzer::patternDefaults(const ast::BindingPattern& pattern) {
    for (const auto& elem : pattern.elements) {
        if (elem.keyExpr) expr(*elem.keyExpr);
        if (elem.target) expr(*elem.target);
        if (elem.defaultValue) expr(*elem.defaultValue);
        if (elem.pattern) patternDefaults(*elem.pattern);
    }
}

void FlowAnalyzer::declarePattern(const ast::BindingPattern& pattern) {
    patternDefaults(pattern);
    for (const auto& name : ast::patternBoundNames(pattern)) {
        declare(name, Type::dynamic());
    }
}

FlowAnalyzer::ScopeSave FlowAnalyzer::saveDeclarations(const std::vector<std::string>& names) {
    ScopeSave saved;
    saved.reserve(names.size());
    for (const auto& name : names) {
        scope_.eraseSideTables(name);
        const auto it = scope_.env.find(name);
        saved.emplace_back(name, it == scope_.env.end() ? std::optional<Type>()
                                                        : std::optional<Type>(it->second));
    }
    return saved;
}

void FlowAnalyzer::restoreDeclarations(const ScopeSave& saved) {
    for (const auto& entry : saved) {
        scope_.eraseSideTables(entry.first);
        if (entry.second.has_value()) {
            scope_.env[entry.first] = *entry.second;
        } else {
            scope_.env.erase(entry.first);
        }
    }
}

void FlowAnalyzer::assign(const std::string& name, Type t) {
    if (mod_.lazyModuleVars.count(name) != 0) {
        if (mod_.reachedModuleVars.insert(name).second) {
            ++mod_.persistentWrites;
        }
    }
    scope_.eraseSideTables(name);
    if (staleAtTopLevel(name)) t = staleJoin(name, t);
    if (scope_.isCell(name)) {
        scope_.cells[name] = join(scope_.cells[name], t);
        return;
    }
    if (const auto it = scope_.env.find(name); it != scope_.env.end()) {
        it->second = t;
        return;
    }
    // Not ours. A closure can only reach an enclosing function's
    // env-backed cells, so that is the only other thing this can be;
    // anything else is either a MODULE binding — one cell for the whole
    // program, which no scope chain from inside a function reaches — or a
    // global, which nothing here tracks.
    if (const uint32_t level = outerCell(name).first; level != 0) {
        Scope* p = scope_.parent;
        for (uint32_t i = 1; i < level; ++i) p = p->parent;
        Type& slot = p->cells.find(name)->second;
        slot = join(slot, t);
        if (InferMemo* memo = mod_.rec()) memo->noteOuterWrite(name, level, t);
        return;
    }
    // Joined, never replaced: this is one fact about a binding the whole
    // program shares, so a write anywhere widens it and none narrows it. That
    // is what makes the table part of the outer fixpoint rather than a record
    // of whichever body was walked last.
    if (mod_.moduleScopeNames.count(name) != 0) {
        Type& slot = mod_.moduleBindings[name];
        const Type joined = join(slot, t);
        if (joined != slot) ++mod_.persistentWrites;
        slot = joined;
    }
}

void FlowAnalyzer::widenAll() {
    scope_.clearSideTables();
    for (auto& entry : scope_.env) entry.second = Type::dynamic();
    for (auto& entry : scope_.cells) entry.second = Type::dynamic();
}

void FlowAnalyzer::widenAssigned(const std::unordered_set<std::string>& assigned) {
    for (const auto& name : assigned) {
        scope_.eraseSideTables(name);
        if (const auto it = scope_.env.find(name); it != scope_.env.end()) {
            it->second = Type::dynamic();
        }
        if (const auto it = scope_.cells.find(name); it != scope_.cells.end()) {
            it->second = Type::dynamic();
        }
    }
}

// ---- dump recording ----------------------------------------------------

size_t FlowAnalyzer::pushStmt(const char* label, uint32_t index, uint32_t depth) {
    if (!record_) return kNoSlot;
    StatementFacts sf;
    sf.depth = depth;
    sf.index = index;
    sf.label = label;
    facts_.statements.push_back(std::move(sf));
    return facts_.statements.size() - 1;
}

void FlowAnalyzer::pushMarker(const char* label, uint32_t depth) {
    if (!record_) return;
    StatementFacts sf;
    sf.depth = depth;
    sf.isMarker = true;
    sf.label = label;
    facts_.statements.push_back(std::move(sf));
}

static Type normalizeForRecord(Type t) {
    if (t.arrayElementsUndecided()) return Type::array();
    if (t.functionReturnsNever() || t.functionReturnsNumber()) return Type::function();
    if (t.isDynamicNumOrUndef()) return Type::dynamic();
    return t;
}

void FlowAnalyzer::closeStmt(size_t slot, const Env& before) {
    if (slot == kNoSlot) return;
    const Env& after = visible();
    std::vector<BindingChange> changes;
    // Both are sorted by name (Env): one walk over the two.
    auto it = before.begin();
    for (const auto& entry : after) {
        const Type afterT = normalizeForRecord(entry.second);
        while (it != before.end() && it->first < entry.first) ++it;
        if (it == before.end() || it->first != entry.first || normalizeForRecord(it->second) != afterT) {
            changes.push_back(BindingChange{entry.first, afterT});
        }
    }
    // `after` is sorted by name, so `changes` is too.
    facts_.statements[slot].changes = std::move(changes);
}

void FlowAnalyzer::recordMerge(const ast::Stmt& mergePoint, const Env& env) {
    if (!record_) return;
    Env norm = env;
    for (auto& entry : norm) entry.second = normalizeForRecord(entry.second);
    mod_.result->mergeBindings[&mergePoint] = std::move(norm);
}

void FlowAnalyzer::fail(Span span, const std::string& what) {
    if (mod_.failed) return;
    mod_.failed = true;
    mod_.diags->error(span, "internal: type inference " + what);
}

// ---- statements --------------------------------------------------------

// An export clause names bindings and evaluates nothing (ECMA-262 16.2.3), so
// it is not a statement of the list at all — it is skipped BEFORE the index is
// taken, or the statement after it would be numbered as though something ran.
// The linker deletes these before a real build reaches inference; a test that
// parses and infers one file directly still meets them.
static bool isExportClause(const ast::Stmt& s) {
    return ast::exactAs<const ast::ExportNamesDecl*>(&s) != nullptr;
}

void FlowAnalyzer::seedHoistedVars(const std::vector<const ast::Stmt*>& body) {
    for (const auto& name : mod_.syntax.hoistedVars(body)) {
        // A parameter of the same name IS the binding (10.2.11 step 27.e
        // copies its value), and seedParams has already typed it. A captured
        // name is one cell for the whole function, which `lookup` finds
        // without a declaration.
        if (scope_.env.count(name) != 0 || scope_.isCell(name)) continue;
        if (scope_.moduleTopLevel && !record_ && !mod_.auditSettled &&
            mod_.lazyModuleVars.count(name) != 0 && mod_.reachedModuleVars.count(name) == 0) {
            continue;
        }
        scope_.env[name] = Type::undefined();
    }
}

template <typename List>
void FlowAnalyzer::hoistFunctionDecls(const List& stmts) {
    for (const auto& s : stmts) {
        if (!s) continue;
        if (const auto* fd = ast::exactAs<const ast::FunctionDecl*>(&*s)) {
            if (!scope_.isCell(fd->name)) {
                scope_.env[fd->name] = Type::function();
            }
        }
    }
}

void FlowAnalyzer::stmtList(const std::vector<ast::StmtPtr>& stmts, uint32_t depth) {
    hoistFunctionDecls(stmts);
    uint32_t index = 0;
    for (const auto& s : stmts) {
        if (s && !isExportClause(*s)) stmt(*s, index++, depth);
    }
}
void FlowAnalyzer::stmtList(const std::vector<const ast::Stmt*>& stmts, uint32_t depth) {
    hoistFunctionDecls(stmts);
    uint32_t index = 0;
    for (const auto* s : stmts) {
        if (s && !isExportClause(*s)) stmt(*s, index++, depth);
    }
}

void FlowAnalyzer::stmt(const ast::Stmt& s, uint32_t index, uint32_t depth) {
    const char* label = statementLabel(s);
    if (label == nullptr) {
        fail(s.span, "saw an unknown statement node kind");
        return;
    }
    // Only a recording walk reports what the statement changed; a probe walk
    // would copy the environment at every statement for nothing.
    const size_t slot = pushStmt(label, index, depth);
    if (slot == kNoSlot) {
        dispatch(s, depth);
        return;
    }
    const Env before = visible();
    dispatch(s, depth);
    closeStmt(slot, before);
}

void FlowAnalyzer::dispatch(const ast::Stmt& s, uint32_t depth) {
    if (const auto* v = ast::exactAs<const ast::VarDecl*>(&s)) {
        // A `let` with no initialiser holds `undefined` at this point, not
        // "number or undefined": the flow analysis is what turns a later single
        // assignment into a precise type, which is why the lattice does not
        // need a union.
        //
        // Annotations are deliberately not consulted. Seeding from one would
        // let it widen what bronze believes, and an untrusted hint makes an
        // annotation something that can only agree with a proof or be
        // discarded. Landing that (with its warnings) is step 5. A
        // destructuring declaration binds names whose values come out of a read
        // this pass does not model, so each is dynamic; the initialiser is
        // still walked, for its effects on call sites.
        if (v->pattern) {
            expr(*v->init);
            declarePattern(*v->pattern);
            return;
        }
        // `var x;` evaluates to nothing (14.3.2.1): a value written before it
        // in this function stays, as lowering keeps it (lowerVarDecl).
        if (v->isVar && !v->init && !scope_.isCell(v->name) && scope_.env.count(v->name) != 0) {
            return;
        }
        if (scope_.moduleTopLevel && mod_.lazyModuleVars.count(v->name) != 0) {
            if (!record_ && !mod_.auditSettled && mod_.reachedModuleVars.count(v->name) == 0) {
                if (InferMemo* memo = mod_.rec()) {
                    memo->noteBinding(v->name, false, Type::never());
                }
                return;
            }
            if (mod_.walkedModuleVars.insert(v->name).second) {
                ++mod_.persistentWrites;
            }
        }
        const auto* maInit =
            (v->isConst && v->init != nullptr) ? ast::exactAs<const ast::MemberAccess*>(v->init.get()) : nullptr;
        const bool suppressSetter = maInit != nullptr && !maInit->optional && !maInit->isPrivate &&
                                    !maInit->property.empty() && !scope_.isCell(v->name);
        const bool savedSuppress = suppressObjectLitSetterReach_;
        if (suppressSetter) suppressObjectLitSetterReach_ = true;
        const Type initT = v->init ? expr(*v->init) : Type::undefined();
        suppressObjectLitSetterReach_ = savedSuppress;
        declare(v->name, initT);
        if (v->init != nullptr && !scope_.isCell(v->name)) {
            noteVarInit(v->name, *v->init, v->isConst);
        }
        return;
    }
    if (const auto* r = ast::exactAs<const ast::ReturnStmt*>(&s)) {
        returnAccum_ = join(returnAccum_, r->value ? expr(*r->value) : Type::undefined());
        return;
    }
    if (const auto* e = ast::exactAs<const ast::ExprStmt*>(&s)) {
        if (scope_.moduleTopLevel && !record_ && !mod_.auditSettled) {
            if (const auto* bin = ast::exactAs<const ast::Binary*>(e->expr.get());
                bin != nullptr && bin->op == ast::BinaryOp::Assign) {
                const ast::Expr* cur = bin->lhs.get();
                while (const auto* ma = ast::exactAs<const ast::MemberAccess*>(cur)) {
                    cur = ma->object.get();
                }
                if (const auto* id = ast::exactAs<const ast::Ident*>(cur);
                    id != nullptr && cur != bin->lhs.get() &&
                    mod_.lazyModuleVars.count(id->name) != 0 &&
                    mod_.reachedModuleVars.count(id->name) == 0) {
                    if (InferMemo* memo = mod_.rec()) {
                        memo->noteBinding(id->name, false, Type::never());
                    }
                    return;
                }
            }
        }
        expr(*e->expr);
        return;
    }
    if (const auto* b = ast::exactAs<const ast::BlockStmt*>(&s)) {
        scopedStmtList(b->stmts, depth + 1);
        return;
    }
    if (const auto* i = ast::exactAs<const ast::IfStmt*>(&s)) {
        ifStmt(*i, depth);
        return;
    }
    if (const auto* w = ast::exactAs<const ast::WhileStmt*>(&s)) {
        LoopParts parts;
        parts.condition = w->condition.get();
        parts.body = &w->body;
        analyzeLoop(parts, depth, s);
        return;
    }
    if (const auto* d = ast::exactAs<const ast::DoWhileStmt*>(&s)) {
        LoopParts parts;
        parts.condition = d->condition.get();
        parts.body = &d->body;
        parts.conditionFirst = false;
        analyzeLoop(parts, depth, s);
        return;
    }
    if (const auto* f = ast::exactAs<const ast::ForStmt*>(&s)) {
        // `for (let i = ...)` binds `i` in the loop's own scope, which
        // spans the condition, the body and the update and ends here.
        std::vector<const ast::Stmt*> initList;
        for (const auto& initStmt : f->init) initList.push_back(initStmt.get());
        const ScopeSave saved = saveDeclarations(mod_.syntax.scopeDeclarations(initList));
        if (!f->init.empty()) {
            pushMarker("init", depth + 1);
            for (const auto& initStmt : f->init) stmt(*initStmt, 0, depth + 2);
        }
        LoopParts parts;
        parts.condition = f->condition.get();
        parts.body = &f->body;
        parts.update = f->update.get();
        analyzeLoop(parts, depth, s);
        restoreDeclarations(saved);
        return;
    }
    if (ast::exactAs<const ast::BreakStmt*>(&s)) {
        if (!breakStack_.empty()) breakStack_.back().push_back(scope_.env);
        return;
    }
    if (ast::exactAs<const ast::ContinueStmt*>(&s)) {
        if (!continueStack_.empty()) continueStack_.back().push_back(scope_.env);
        return;
    }
    if (ast::exactAs<const ast::DebuggerStmt*>(&s)) {
        return;
    }
    if (const auto* sw = ast::exactAs<const ast::SwitchStmt*>(&s)) {
        switchStmt(*sw, depth);
        return;
    }
    if (const auto* tr = ast::exactAs<const ast::TryStmt*>(&s)) {
        tryStmt(*tr, depth);
        return;
    }
    if (const auto* th = ast::exactAs<const ast::ThrowStmt*>(&s)) {
        if (th->value) expr(*th->value);
        return;
    }
    if (const auto* lb = ast::exactAs<const ast::LabeledStmt*>(&s)) {
        // A label changes where a jump inside the statement goes, and
        // nothing about the types the statement produces.
        if (lb->body) stmt(*lb->body, 0, depth + 1);
        return;
    }
    if (const auto* fo = ast::exactAs<const ast::ForOfStmt*>(&s)) {
        keyedLoop(s, fo->iterable.get(), fo->name, fo->pattern.get(), fo->isLet || fo->isConst,
                  fo->body, depth);
        return;
    }
    if (const auto* fi = ast::exactAs<const ast::ForInStmt*>(&s)) {
        keyedLoop(s, fi->object.get(), fi->name, fi->pattern.get(), fi->isLet || fi->isConst,
                  fi->body, depth);
        return;
    }
    if (const auto* cd = ast::exactAs<const ast::ClassDecl*>(&s)) {
        // A class is a constructor function value, and each of its methods is a
        // closure — the same two facts the branch below states about a nested
        // declaration.
        declare(cd->name, Type::function());
        // `|| isAsync` at every method site (inside `analyzeClassBody`): an
        // async function's call value is the PROMISE (27.7.5.1), not what its
        // body returns, which is exactly the generator's reason for forcing
        // dynamic.
        analyzeClassBody(cd->name, cd->methods);
        return;
    }
    if (const auto* fd = ast::exactAs<const ast::FunctionDecl*>(&s)) {
        // A nested declaration is a closure value, so it carries no module
        // function index and no direct call.
        declare(fd->name, Type::function());
        const Type ret = analyzeNested(*fd, fd->name, fd->params, fd->body, fd->span,
                                       fd->isGenerator || fd->isAsync);
        if (!fd->isGenerator && !fd->isAsync) {
            if (ret.is(TypeKind::Never)) {
                scope_.env[fd->name] = Type::functionReturningNever();
                if (scope_.isCell(fd->name)) scope_.cells[fd->name] = Type::functionReturningNever();
            } else if (ret.is(TypeKind::Number)) {
                scope_.env[fd->name] = Type::functionReturningNumber();
                if (scope_.isCell(fd->name)) scope_.cells[fd->name] = Type::functionReturningNumber();
            }
        }
        return;
    }
    // Every statement kind `statementLabel` names has a case above, so this
    // is only reached by one added to the AST and not to this dispatch.
    // Widening is the sound answer to a construct whose effects are unknown,
    // and `stmt` has already refused anything `statementLabel` does not know.
    widenAll();
}

// for-of and for-in: one loop each, whose head binds names this pass
// proves nothing about — the element comes out of an indexed read and the
// key out of an enumeration, and neither has a type here.
//
// Walking the BODY is not an optimization. A call written only inside one of
// these loops was invisible to the widening pass, so a callee could be proven
// `number` while a string reached it from the loop — an unsound proof of
// exactly the shape a non-simple parameter list rules out.
//
// A `let`/`const` head is a fresh binding per iteration, scoped to the loop.
// A `var` head, or a head naming existing bindings, ASSIGNS the enclosing
// bindings — the function's hoisted var among them — which code after the
// loop reads: they are widened, not shadowed.
void FlowAnalyzer::keyedLoop(const ast::Stmt& s, const ast::Expr* source, const std::string& name,
               const ast::BindingPattern* pattern, bool declaresHead,
               const std::vector<ast::StmtPtr>& body, uint32_t depth) {
    if (source) expr(*source);
    std::vector<std::string> headNames =
        pattern ? ast::patternBoundNames(*pattern) : std::vector<std::string>{name};
    if (!declaresHead) {
        widenAssigned(std::unordered_set<std::string>(headNames.begin(), headNames.end()));
        LoopParts parts;
        parts.body = &body;
        analyzeLoop(parts, depth, s);
        return;
    }
    const ScopeSave saved = saveDeclarations(headNames);
    if (pattern) {
        declarePattern(*pattern);
    } else if (!name.empty()) {
        declare(name, Type::dynamic());
    }
    LoopParts parts;
    parts.body = &body;
    analyzeLoop(parts, depth, s);
    restoreDeclarations(saved);
}

// A switch is many paths through one statement list, and this pass models
// no path splitting below a statement. So every case is walked for its
// effects — the case expressions are ordinary code, and so are the bodies
// — and the environment that survives is the entry one, widened. Sound
// because widening only ever loses precision, and it is what makes the
// call sites inside a case visible to the signature fixpoint.
void FlowAnalyzer::switchStmt(const ast::SwitchStmt& sw, uint32_t depth) {
    if (sw.discriminant) expr(*sw.discriminant);
    // A switch IS a breakable statement (ECMA-262 14.12), so an
    // unlabelled `break` inside one targets it and not an enclosing loop.
    breakStack_.emplace_back();
    const Env entry = scope_.env;
    for (const auto& c : sw.cases) {
        if (c.test) expr(*c.test);
        if (c.body.empty()) continue;
        pushMarker(c.test ? "case" : "default", depth + 1);
        scopedStmtList(c.body, depth + 2);
    }
    breakStack_.pop_back();
    scope_.env = entry;
    widenAssigned(mod_.syntax.assignedNames(sw));
    recordMerge(sw, scope_.env);
}

// A try statement is three paths through one construct, and — like a
// switch — this pass models no path splitting below a statement. The
// catch clause is entered from an unknown point in the try block, so
// nothing the try block established survives into it, and nothing either
// of them established survives the statement.
//
// Walking all three matters for more than precision: a call written only inside
// a `try` has to be visible to the call-graph signature fixpoint, and an
// invisible call site is an unsound proof. Only bindings assigned in the try,
// catch, or finally are widened; unmutated bindings preserve their proven types.
void FlowAnalyzer::tryStmt(const ast::TryStmt& t, uint32_t depth) {
    const Env entry = scope_.env;
    pushMarker("block", depth + 1);
    scopedStmtList(t.body, depth + 2);
    if (t.hasCatch) {
        const ScopeSave saved =
            saveDeclarations(t.catchPattern
                                 ? ast::patternBoundNames(*t.catchPattern)
                                 : std::vector<std::string>{t.catchName});
        if (t.hasCatchParam) {
            if (t.catchPattern) {
                declarePattern(*t.catchPattern);
            } else {
                // Any value can be thrown, so a catch parameter is the one
                // binding whose type is dynamic by definition rather than
                // for want of a proof.
                declare(t.catchName, Type::dynamic());
            }
        }
        pushMarker("catch", depth + 1);
        scopedStmtList(t.catchBody, depth + 2);
        restoreDeclarations(saved);
    }
    if (t.hasFinally) {
        pushMarker("finally", depth + 1);
        scopedStmtList(t.finallyBody, depth + 2);
    }
    scope_.env = entry;
    widenAssigned(mod_.syntax.assignedNames(t));
    recordMerge(t, scope_.env);
}

// One structured loop. The header environment is the join of the loop's
// entry, the end of the body, and every `continue`; iterate until it
// stops moving. Probe iterations never record, so the dump gets the body
// exactly once, from a final run over the converged header.
void FlowAnalyzer::analyzeLoop(const LoopParts& parts, uint32_t depth, const ast::Stmt& stmt) {
    const Span span = stmt.span;
    Env header = scope_.env;
    bool converged = false;
    for (uint32_t iter = 0; iter <= flowIterationBound(header.size() + scope_.cells.size()); ++iter) {
        const Env beforeHeader = header;
        const Env beforeCells = scope_.cells;
        runLoopOnce(parts, header, depth, /*record=*/false);
        header = joinEnv(header, scope_.env);
        for (const Env& e : loopContinues_) header = joinEnv(header, e);
        if (header == beforeHeader && scope_.cells == beforeCells) {
            converged = true;
            break;
        }
    }
    if (!converged) {
        fail(span, "loop binding types did not converge");
        return;
    }

    runLoopOnce(parts, header, depth, record_);
    // The converged header already subsumes the end of the body, so it
    // is also the environment on the loop's normal exit; a `break` can
    // leave from anywhere inside, so those merge in separately.
    Env exit = header;
    for (const Env& e : loopBreaks_) exit = joinEnv(exit, e);
    // One recorded answer for every merge this loop builds. `exit`
    // subsumes the converged header (it is that header joined with the
    // `break` environments), and the header in turn subsumes the entry
    // edge, the end of the body and every `continue` — so this is an
    // upper bound of every edge into the header, the update/condition
    // block and the exit block alike. Lowering needs exactly that: it
    // types the header's parameters before it has lowered the back edge.
    recordMerge(stmt, exit);
    scope_.env = std::move(exit);
}

void FlowAnalyzer::runLoopOnce(const LoopParts& parts, const Env& header, uint32_t depth, bool record) {
    scope_.env = header;
    breakStack_.emplace_back();
    continueStack_.emplace_back();
    const bool saved = record_;
    record_ = record;
    if (parts.conditionFirst && parts.condition != nullptr) expr(*parts.condition);
    if (parts.body != nullptr && !parts.body->empty()) {
        pushMarker("body", depth + 1);
        scopedStmtList(*parts.body, depth + 2);
    }
    if (!parts.conditionFirst && parts.condition != nullptr) expr(*parts.condition);
    if (parts.update != nullptr) expr(*parts.update);
    record_ = saved;
    loopBreaks_ = std::move(breakStack_.back());
    breakStack_.pop_back();
    loopContinues_ = std::move(continueStack_.back());
    continueStack_.pop_back();
}

namespace {

void seedParams(Scope& scope, const std::vector<ast::Param>& params,
                const std::vector<Type>& paramTypes) {
    auto seedOne = [&](const std::string& name, Type t) {
        if (scope.isCell(name)) {
            scope.cells[name] = join(scope.cells[name], t);
        } else {
            scope.env[name] = t;
        }
    };
    for (size_t i = 0; i < params.size(); ++i) {
        const Type t = i < paramTypes.size() ? paramTypes[i] : Type::dynamic();
        // A pattern parameter has no name of its own, and nothing is known
        // about the names it does bind: they come out of a dynamic read of a
        // value whose shape this pass does not track.
        if (params[i].pattern) {
            for (const auto& bound : ast::patternBoundNames(*params[i].pattern)) {
                seedOne(bound, Type::dynamic());
            }
            continue;
        }
        seedOne(params[i].name, t);
    }
}

}  // namespace

Env joinEnv(const Env& a, const Env& b) {
    Env out;
    out.reserve(std::min(a.size(), b.size()));
    // Both sides are in name order, so one merge walk pairs them up.
    auto ia = a.begin();
    auto ib = b.begin();
    while (ia != a.end() && ib != b.end()) {
        const int c = ia->first.compare(ib->first);
        if (c < 0) {
            ++ia;
        } else if (c > 0) {
            ++ib;
        } else {
            // A name in only one side is a block-scoped declaration that did
            // not survive the merge; dropping it makes a later read answer
            // Dynamic, which is the sound direction.
            out.appendSorted(ia->first, join(ia->second, ib->second));
            ++ia;
            ++ib;
        }
    }
    return out;
}

namespace {

FunctionOutcome walkFunction(ModuleContext& mod, const FunctionAnalysisArgs& args);

}  // namespace

// A probe walk goes through the memo (types/infer_memo.h), which replays a walk
// whose reads have not moved; the recording walk always walks, because filling
// the side tables is what it is for.
FunctionOutcome analyzeFunction(ModuleContext& mod, const FunctionAnalysisArgs& args) {
    if (mod.memo == nullptr || args.record || mod.failed) return walkFunction(mod, args);
    return mod.memo->analyze(mod, args, &walkFunction);
}

namespace {

FunctionOutcome walkFunction(ModuleContext& mod, const FunctionAnalysisArgs& args) {
    Scope scope;
    scope.parent = args.parent;
    scope.thisClass = args.thisClass;
    scope.methodIndex = args.methodIndex;
    scope.thisMethod = args.thisMethod;
    scope.thisFromNew = args.thisFromNew;
    scope.ctorIndex = args.ctorIndex;
    scope.moduleTopLevel = args.moduleTopLevel;
    // The same union lowering builds: a name assigned inside a `try` lives in
    // an environment record, and `queries.h`'s rule is that inference must
    // believe about a variable exactly what lowering decided about where it
    // lives. Flow sensitivity on a cell would be unsound — a handler can
    // observe any of the writes.
    scope.captured = &mod.syntax.cellNames(args.body);

    static const std::vector<ast::Param> kEmptyParams;
    const auto& params = args.params != nullptr ? *args.params : kEmptyParams;

    FunctionFacts facts;
    facts.name = args.qualifiedName;
    facts.index = args.moduleIndex;
    facts.directCallable = args.directCallable;
    facts.paramNames.reserve(params.size());
    for (const auto& p : params) facts.paramNames.push_back(p.name);
    facts.signature.params = args.paramTypes;
    for (auto& pt : facts.signature.params) pt = normalizeForRecord(pt);

    // The env-backed cells are one value per name over the whole function, so
    // a write late in the body has to be visible to a read early in it. That
    // is a fixpoint, not a forward walk — run the body until the cells stop
    // moving, then once more for real.
    const bool nested = args.parent != nullptr && args.site != nullptr;
    if (nested) {
        if (const auto it = mod.nestedCells.find(args.site); it != mod.nestedCells.end()) {
            scope.cells = it->second;
        }
    }
    bool converged = false;
    Type probeReturn = Type::dynamic();
    for (uint32_t iter = 0; iter <= flowIterationBound(scope.cells.size()); ++iter) {
        const Env beforeCells = scope.cells;
        scope.env.clear();
        scope.clearSideTables();
        seedParams(scope, params, args.paramTypes);
        FlowAnalyzer probe(mod, scope, facts, args.qualifiedName, /*record=*/false);
        probe.runParamDefaults(params);
        probe.runBody(args.body);
        if (mod.failed) return FunctionOutcome{Type::dynamic(), false};
        if (scope.cells == beforeCells) {
            converged = true;
            probeReturn = probe.inferredReturn(args.body);
            break;
        }
    }
    if (nested) mod.nestedCells[args.site] = scope.cells;
    if (!converged) {
        mod.failed = true;
        mod.diags->error(args.span, "internal: type inference captured-variable types did not "
                                   "converge in '" + args.qualifiedName + "'");
        return FunctionOutcome{Type::dynamic(), false};
    }

    // The slot is reserved before the final walk so that functions nested
    // inside this one, which append as they are discovered, land after it.
    size_t slot = kNoSlot;
    if (args.record) {
        mod.result->functions.emplace_back();
        slot = mod.result->functions.size() - 1;
    }

    // The recording walk. A probe round records nothing, and its last probe
    // walk already ran over exactly these cells, so walking again would repeat
    // it — and, for a nested function, repeat every function nested inside it.
    Type bodyReturn = probeReturn;
    if (args.record) {
        scope.env.clear();
        scope.clearSideTables();
        seedParams(scope, params, args.paramTypes);
        FlowAnalyzer recorder(mod, scope, facts, args.qualifiedName, /*record=*/true);
        recorder.runParamDefaults(params);
        recorder.runBody(args.body);
        if (mod.failed) return FunctionOutcome{Type::dynamic(), false};
        bodyReturn = recorder.inferredReturn(args.body);
    }

    // The module top level DECLARES the module bindings, so its own scope is
    // where most of what they hold is decided — `const _vector = new Vector3()`
    // is a statement of this body and of no other. Writes from inside functions
    // reach the table through `assign`; this is the other half.
    if (args.moduleTopLevel) {
        for (const Env* half : {&scope.env, &scope.cells}) {
            for (const auto& [name, t] : *half) {
                if (mod.moduleScopeNames.count(name) == 0) continue;
                Type& held = mod.moduleBindings[name];
                const Type joined = join(held, t);
                if (joined != held) ++mod.persistentWrites;
                held = joined;
            }
        }
    }

    // A generator's body describes the WALK, not the call. 27.5.1.2 runs none
    // of it at the call and hands back a generator object, so a `return 7` in
    // there is the `value` of the final result and says nothing about what
    // `f()` evaluates to. Reading it would be worse than imprecise: a caller
    // told to expect a number coerces the object it actually gets, which is a
    // ToNumber on an object and a hard error at runtime — and only for a
    // numeric return, because the other types need no coercion to be wrong.
    const Type returnType = normalizeForRecord(args.isGenerator ? Type::dynamic() : bodyReturn);
    facts.signature.returnType = returnType;
    // A closure's only queryable proof (signature specialization excludes it,
    // so its parameters stay dynamic — but what its body returns is a fact
    // about the body alone, and throwing it away is what made every annotation
    // on a closure unprovable).
    if (args.record && args.site != nullptr) mod.result->closureReturns[args.site] = returnType;
    // Ordered map in, sorted vector out.
    for (const auto& cell : scope.cells) {
        facts.cells.push_back(BindingChange{cell.first, normalizeForRecord(cell.second)});
    }
    if (slot != kNoSlot) mod.result->functions[slot] = std::move(facts);
    return FunctionOutcome{returnType, true};
}

}  // namespace

}  // namespace bronze::types
