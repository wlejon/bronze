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
