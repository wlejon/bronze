// Binding patterns, parameter defaults and spread.
//
// One seam, because the three are one mechanism seen from three sides: a
// default is a branch on `undefined`, a rest element is "everything left" of
// a walk, and a spread is that same walk feeding a container. Splitting them
// would put the `undefined`-and-only-`undefined` rule in three places.

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ast/queries.h"
#include "ast/ast.h"
#include "lower/lowerer.h"

namespace bronze::lower {

namespace {
// The immediate `pattern.check` carries, matching the runtime's kinds.
constexpr int32_t kPatternKindArray = 0;
constexpr int32_t kPatternKindObject = 1;

// Whether evaluating `e` is seen by nothing but its value's user.
bool doesNothing(const ast::Expr& e) {
    if (const auto* list = ast::exactAs<const ast::ArrayLit*>(&e)) return list->elements.empty();
    if (const auto* object = ast::exactAs<const ast::ObjectLit*>(&e)) return object->props.empty();
    return ast::exactAs<const ast::NumberLit*>(&e) || ast::exactAs<const ast::StringLit*>(&e) ||
           ast::exactAs<const ast::BoolLit*>(&e) || ast::exactAs<const ast::NullLit*>(&e) ||
           ast::exactAs<const ast::UndefinedLit*>(&e) ||
           ast::exactAs<const ast::FunctionExpr*>(&e);
}
}  // namespace

// `current === undefined ? <default> : current`, as a real branch.
//
// Two rules are load-bearing and both are visible in this shape. The test is
// STRICT equality with `undefined`, so `f(1, null)` binds `null` and does not
// fire the default — the single most commonly botched rule here. And the
// default is lowered inside its own block, so its side effects happen on
// exactly the calls that omitted the argument and on no others; a select over
// two already-evaluated operands would run them every time.
std::optional<Lowerer::Value> Lowerer::emitDefaultIfUndefined(Value current,
                                                              const ast::Expr& defaultExpr,
                                                              const std::string& bindingName,
                                                              il::Function& ilFn) {
    Value cur = boxValueIfNeeded(current, ilFn);

    il::ValueId undefId = emitConstUndefined(ilFn);
    il::ValueId isUndef = ilFn.valueCount++;
    il::Instruction eqInst;
    eqInst.op = il::Op::StrictEq;
    eqInst.type = il::Type::Bool;
    eqInst.result = isUndef;
    eqInst.operands = {cur.id, undefId};
    emitInst(ilFn, eqInst);

    // Not cold: a default runs on every call that leaves its argument out,
    // which is as often the common case as not (three.js's Euler.set(x, y,
    // z) takes `order` from its default on every call). Marked cold, it laid
    // out a hot inlined body as an off-path arm and weighed its values as
    // rarely read.
    il::BlockId bDefault = createBlock(ilFn);
    il::BlockId bJoin = createBlock(ilFn);
    const size_t entryBlockIdx = currentBlockIdx_;
    auto statePre = snapshotVarStates();

    setCurrentBlock(bDefault);
    // 8.6.2 through 14.3.3.3 / 15.1.3: the initializer of a SingleNameBinding
    // is a NamedEvaluation position, so an anonymous function here takes the
    // binding's name rather than "".
    auto defOpt = bindingName.empty() ? lowerExpr(defaultExpr, ilFn)
                                      : lowerNamedEvaluation(defaultExpr, sourceSpelling(bindingName), ilFn);
    if (!defOpt) return std::nullopt;
    auto stateDefault = snapshotVarStates();
    const bool defaultReaches = !currentBlockIsTerminated(ilFn);
    const size_t defaultEndBlockIdx = currentBlockIdx_;

    // The result is always dynamic: the two arms are an argument the caller
    // passed and whatever the default computed, and nothing proves they share
    // an unboxed type.
    il::ValueId resParamId = ilFn.valueCount++;
    ilFn.blocks[bJoin].params.push_back({resParamId, il::Type::Dynamic});
    ExprJoin join = makeExprJoin(statePre, stateDefault, bJoin, ilFn);

    // The skip edge's coercions feed the entry block's branch, so they have
    // to be emitted there rather than in the default's block.
    setCurrentBlock(entryBlockIdx);
    std::vector<il::ValueId> skipArgs{cur.id};
    appendExprJoinArgs(skipArgs, join, statePre, ilFn);

    il::Instruction brInst;
    brInst.op = il::Op::Branch;
    brInst.type = il::Type::Void;
    brInst.result = il::kNoValue;
    brInst.operands = {isUndef};
    brInst.target = il::BlockTarget{.block = bDefault, .args = {}};
    brInst.elseTarget = il::BlockTarget{.block = bJoin, .args = std::move(skipArgs)};
    ilFn.blocks[entryBlockIdx].instructions.push_back(brInst);

    if (defaultReaches) {
        setCurrentBlock(defaultEndBlockIdx);
        Value defBoxed = boxValueIfNeeded(*defOpt, ilFn);
        std::vector<il::ValueId> args{defBoxed.id};
        appendExprJoinArgs(args, join, stateDefault, ilFn);
        il::Instruction jmpInst;
        jmpInst.op = il::Op::Jump;
        jmpInst.type = il::Type::Void;
        jmpInst.result = il::kNoValue;
        jmpInst.target = il::BlockTarget{.block = bJoin, .args = std::move(args)};
        emitInst(ilFn, jmpInst);
    }

    setCurrentBlock(bJoin);
    restoreVarStates(statePre);
    bindExprJoinParams(join);
    return Value{resParamId, il::Type::Dynamic};
}

// The source, checked once before any element is read. It is what lets every
// read below assume a walkable value, and what lets the diagnostic name the
// construct that asked rather than for-of.
Lowerer::Value Lowerer::emitPatternCheck(Value source, bool isObject, Span at, il::Function& ilFn) {
    Value boxed = boxValueIfNeeded(source, ilFn);
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::PatternCheck;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.operands = {boxed.id};
    inst.immI32 = isObject ? kPatternKindObject : kPatternKindArray;
    inst.span = at;
    emitInst(ilFn, inst);
    return Value{res, il::Type::Dynamic};
}

bool Lowerer::bindPatternName(const std::string& name, Value value, const PatternTarget& target,
                              Span span, il::Function& ilFn) {
    Value boxed = boxValueIfNeeded(value, ilFn);
    if (target.declare) {
        if (!declareVariable(name, boxed.type, target.isConst, target.isLet, target.isVar,
                             /*isInitialized=*/true, boxed.id, span)) {
            return false;
        }
        VarBinding& bound = varBindings_[activeVarMap_[name]];
        if (bound.inEnv) {
            emitEnvSet(envDepthOf(bound.envScopeIndex), bound.envSlot, boxed, ilFn);
        }
        return true;
    }
    // An assignment target resolves exactly as `x = v` does: a binding of this
    // function, or a slot in an enclosing scope's environment record. Two
    // resolutions of the same name by different means is how the update path
    // and the assignment path once disagreed.
    auto it = activeVarMap_.find(name);
    if (it != activeVarMap_.end()) {
        if (!refuseConstAssignment(varBindings_[it->second], ilFn)) {
            writeBinding(varBindings_[it->second], boxed, ilFn);
        }
        return true;
    }
    uint32_t depth = 0;
    uint32_t index = 0;
    if (currentEnvValue_ != il::kNoValue && findEnclosingEnvVar(name, depth, index)) {
        emitEnvSet(depth, index, boxed, ilFn, /*assigning=*/true);
        return true;
    }
    if (writesGlobalObject(name)) {
        // A destructuring ASSIGNMENT target that names nothing: a global
        // reference, written as `x = v` writes one (emitUnresolvedPut).
        emitUnresolvedPut(name, boxed, span, ilFn);
        return true;
    }
    diags_.error(span, "cannot assign to '" + name + "'");
    return false;
}

// The reference half of `({ k: o.a } = src)`, evaluated where the spec puts it:
// before the element this target will receive is read (13.15.5.2). It is
// written once the value (and its default, if any) exists.
std::optional<Lowerer::PropertyReference> Lowerer::lowerPatternReference(const ast::Expr& target,
                                                                         il::Function& ilFn) {
    bool isProperty = false;
    auto ref = lowerPropertyReference(target, /*again=*/false, isProperty, ilFn);
    if (!isProperty) diags_.error(target.span, "internal: a destructuring target that is not a reference");
    return ref;
}

bool Lowerer::lowerPattern(const ast::BindingPattern& pattern, Value source,
                           const PatternTarget& target, il::Function& ilFn, Span at) {
    if (at.end == 0) at = pattern.span;   // (no expression: it names none)
    Value checked = emitPatternCheck(source, pattern.isObject, at, ilFn);
    return pattern.isObject ? lowerObjectPattern(pattern, checked, target, ilFn)
                            : lowerArrayPattern(pattern, checked, target, ilFn, at);
}

// The first `n` elements of a dense array, or of a view that is that long.
std::vector<il::ValueId> Lowerer::emitFirstElements(Value source, size_t n, bool ofView, il::Function& ilFn) {
    std::vector<il::ValueId> read;
    for (size_t i = 0; i < n; ++i) {
        il::Instruction get;
        get.type = il::Type::Dynamic;
        if (ofView) {
            il::Instruction index;
            index.op = il::Op::ConstF64;
            index.type = il::Type::F64;
            index.result = ilFn.valueCount++;
            index.immF64 = static_cast<double>(i);
            emitInst(ilFn, index);
            get.op = il::Op::ElemGet;
            get.operands = {source.id, boxValueIfNeeded(Value{index.result, il::Type::F64}, ilFn).id};
            get.immI32 = il::kElemFlagWordViewReceiver | il::kElemFlagProvenIntegralIndex;
        } else {
            get.op = il::Op::PropGet;
            get.operands = {source.id};
            get.keyIndex = getKeyConstantIndex(std::to_string(i));
            get.icIndex = icSiteCounter_++;
        }
        get.result = ilFn.valueCount++;
        emitInst(ilFn, get);
        read.push_back(get.result);
    }
    return read;
}

// The next value of an open record, for `elem`. An elision has the iterator
// stepped and its result's `value` not read (8.6.2, Elision).
il::ValueId Lowerer::emitIteratorElement(il::ValueId record, const ast::PatternElement& elem, il::Function& ilFn) {
    il::Instruction step;
    step.result = ilFn.valueCount++;
    step.operands = {record};
    if (elem.name.empty() && !elem.pattern && !elem.target) {
        step.op = il::Op::Call;
        step.type = il::Type::Dynamic;
        step.calleeIndex = registerExternalFunction("bronze_iter_skip", il::Type::Dynamic, {il::Type::Dynamic});
        emitInst(ilFn, step);
        return step.result;
    }
    step.op = il::Op::IterStep;
    step.type = il::Type::Bool;
    emitInst(ilFn, step);
    il::Instruction read;
    read.op = il::Op::IterValue;
    read.type = il::Type::Dynamic;
    read.result = ilFn.valueCount++;
    read.operands = {record};
    emitInst(ilFn, read);
    return read.result;
}

// `[a, b = 1, [c],...rest]` — 8.6.2 ArrayBindingPattern, which is defined over
// an ITERATOR and not over indices. That is what makes `const [first] = mySet`
// work, and it is why the reads below are a straight-line chain of `iter.step`
// / `iter.value` rather than a cursor threaded through an advance: the record
// holds the cursor, and a string's code-point step lives inside it where it
// belongs.
//
// `iter.step`'s boolean result is deliberately unused: an exhausted record
// answers `undefined`, which is exactly what an element past the end of the
// source must see so that its default can fire.
bool Lowerer::lowerArrayPattern(const ast::BindingPattern& pattern, Value source,
                                const PatternTarget& target, il::Function& ilFn, Span at) {
    const auto isSimplePositional = [&]() {
        if (pattern.elements.empty() || pattern.elements.size() > 8) return false;
        for (const auto& elem : pattern.elements) {
            if (elem.isRest || elem.target != nullptr) return false;
            // An assignment's elements are read before the first of them is
            // written, where 13.15.5.5 writes each as it is read: the same
            // thing when every target is a name with no default, since
            // writing a binding reads nothing of the source (`[a, b] = [b, a]`).
            if (!target.declare && (elem.pattern || elem.defaultValue || elem.name.empty())) return false;
            // A default is evaluated between two steps of the iterator, which
            // shows when it does anything.
            if (elem.defaultValue && !doesNothing(*elem.defaultValue)) return false;
        }
        return true;
    };

    const bool simple = isSimplePositional();
    if (simple && !patternIsSeen(pattern, target)) {
        const size_t n = pattern.elements.size();
        il::BlockId bFast = createBlock(ilFn);
        il::BlockId bCheckTa = createBlock(ilFn);
        il::BlockId bFastTa = createBlock(ilFn);
        il::BlockId bSlow = createBlock(ilFn);
        il::BlockId bJoin = createBlock(ilFn);

        for (size_t i = 0; i < n; ++i) {
            il::ValueId paramId = ilFn.valueCount++;
            ilFn.blocks[bJoin].params.push_back({paramId, il::Type::Dynamic});
        }

        il::ValueId isDense = ilFn.valueCount++;
        il::Instruction isDenseInst;
        isDenseInst.op = il::Op::IsDenseArray;
        isDenseInst.type = il::Type::Bool;
        isDenseInst.result = isDense;
        isDenseInst.operands = {source.id};
        isDenseInst.immI32 = static_cast<int32_t>(n - 1);
        emitInst(ilFn, isDenseInst);

        il::Instruction brInst;
        brInst.op = il::Op::Branch;
        brInst.type = il::Type::Void;
        brInst.result = il::kNoValue;
        brInst.operands = {isDense};
        brInst.target = il::BlockTarget{.block = bFast, .args = {}};
        brInst.elseTarget = il::BlockTarget{.block = bCheckTa, .args = {}};
        emitInst(ilFn, brInst);

        // Fast path 1: direct property get by index on proven dense array
        setCurrentBlock(bFast);
        std::vector<il::ValueId> fastArgs = emitFirstElements(source, n, /*ofView=*/false, ilFn);
        il::Instruction jmpFast;
        jmpFast.op = il::Op::Jump;
        jmpFast.type = il::Type::Void;
        jmpFast.result = il::kNoValue;
        jmpFast.target = il::BlockTarget{.block = bJoin, .args = std::move(fastArgs)};
        emitInst(ilFn, jmpFast);

        // Fast path 2: pristine Float32Array (e.g. `const [r, g, b] = this._components`)
        setCurrentBlock(bCheckTa);
        il::ValueId isTa = ilFn.valueCount++;
        il::Instruction isTaInst;
        isTaInst.op = il::Op::IsTypedArray;
        isTaInst.type = il::Type::Bool;
        isTaInst.result = isTa;
        isTaInst.operands = {source.id};
        isTaInst.immI32 = static_cast<int32_t>(BRONZE_ABI_TA_KIND_FLOAT32) | il::kTypedArrayPristineLength;
        emitInst(ilFn, isTaInst);

        il::Instruction brTa;
        brTa.op = il::Op::Branch;
        brTa.type = il::Type::Void;
        brTa.result = il::kNoValue;
        brTa.operands = {isTa};
        brTa.target = il::BlockTarget{.block = bFastTa, .args = {}};
        brTa.elseTarget = il::BlockTarget{.block = bSlow, .args = {}};
        emitInst(ilFn, brTa);

        setCurrentBlock(bFastTa);
        std::vector<il::ValueId> fastTaArgs = emitFirstElements(source, n, /*ofView=*/true, ilFn);
        il::Instruction jmpFastTa;
        jmpFastTa.op = il::Op::Jump;
        jmpFastTa.type = il::Type::Void;
        jmpFastTa.result = il::kNoValue;
        jmpFastTa.target = il::BlockTarget{.block = bJoin, .args = std::move(fastTaArgs)};
        emitInst(ilFn, jmpFastTa);

        // Slow path: full iterator protocol for non-arrays or short arrays
        setCurrentBlock(bSlow);
        il::ValueId recId = ilFn.valueCount++;
        il::Instruction openInst;
        openInst.op = il::Op::IterOpen;
        openInst.type = il::Type::Dynamic;
        openInst.result = recId;
        openInst.operands = {source.id};
    openInst.span = at;
        emitInst(ilFn, openInst);

        std::vector<il::ValueId> slowArgs;
        slowArgs.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            slowArgs.push_back(emitIteratorElement(recId, pattern.elements[i], ilFn));
        }
        emitIterClose(recId, /*suppress=*/false, ilFn);

        il::Instruction jmpSlow;
        jmpSlow.op = il::Op::Jump;
        jmpSlow.type = il::Type::Void;
        jmpSlow.result = il::kNoValue;
        jmpSlow.target = il::BlockTarget{.block = bJoin, .args = std::move(slowArgs)};
        emitInst(ilFn, jmpSlow);

        // Join block: bind elements
        setCurrentBlock(bJoin);
        for (size_t i = 0; i < n; ++i) {
            const auto& elem = pattern.elements[i];
            Value value{ilFn.blocks[bJoin].params[i].id, il::Type::Dynamic};
            if (elem.defaultValue) {
                auto withDefault = emitDefaultIfUndefined(
                    value, *elem.defaultValue, elem.pattern ? std::string{} : elem.name, ilFn);
                if (!withDefault) return false;
                value = *withDefault;
            }
            if (elem.pattern) {
                if (!lowerPattern(*elem.pattern, value, target, ilFn)) return false;
            } else if (!elem.name.empty()) {
                if (!bindPatternName(elem.name, value, target, elem.span, ilFn)) return false;
            }
        }
        return true;
    }

    // A dense array's elements are read at once: nothing between two of them
    // runs code that could change one. Of anything else each step is taken when
    // the one before has been bound, as its code may read what was.
    PatternWalk walk;
    il::BlockId bJoin = il::kNoBlock;
    const auto enter = [&](il::BlockId block, std::vector<il::ValueId> args) {
        il::Instruction jump;
        jump.op = il::Op::Jump;
        jump.type = il::Type::Void;
        jump.result = il::kNoValue;
        jump.target = il::BlockTarget{.block = block, .args = std::move(args)};
        emitInst(ilFn, jump);
        setCurrentBlock(block);
    };
    const auto constBool = [&](bool v) {
        il::Instruction c;
        c.op = il::Op::ConstBool;
        c.type = il::Type::Bool;
        c.result = ilFn.valueCount++;
        c.immI32 = v ? 1 : 0;
        emitInst(ilFn, c);
        return c.result;
    };
    const size_t n = pattern.elements.size();
    if (simple) {
        const il::BlockId bDense = createBlock(ilFn);
        const il::BlockId bOpen = createBlock(ilFn);
        bJoin = createBlock(ilFn);
        il::Instruction dense;
        dense.op = il::Op::IsDenseArray;
        dense.type = il::Type::Bool;
        dense.result = ilFn.valueCount++;
        dense.operands = {source.id};
        dense.immI32 = static_cast<int32_t>(n - 1);
        emitInst(ilFn, dense);
        il::Instruction br;
        br.op = il::Op::Branch;
        br.type = il::Type::Void;
        br.operands = {dense.result};
        br.target = il::BlockTarget{.block = bDense, .args = {}};
        br.elseTarget = il::BlockTarget{.block = bOpen, .args = {}};
        emitInst(ilFn, br);
        setCurrentBlock(bDense);
        std::vector<il::ValueId> read = emitFirstElements(source, n, /*ofView=*/false, ilFn);
        read.push_back(emitConstUndefined(ilFn));
        read.push_back(constBool(true));
        enter(bJoin, std::move(read));
        setCurrentBlock(bOpen);

        // And so are those of a Float32Array as it was made.
        const il::BlockId bView = createBlock(ilFn);
        const il::BlockId bIterate = createBlock(ilFn);
        il::Instruction view;
        view.op = il::Op::IsTypedArray;
        view.type = il::Type::Bool;
        view.result = ilFn.valueCount++;
        view.operands = {source.id};
        view.immI32 = static_cast<int32_t>(BRONZE_ABI_TA_KIND_FLOAT32) | il::kTypedArrayPristineLength;
        emitInst(ilFn, view);
        br.operands = {view.result};
        br.target = il::BlockTarget{.block = bView, .args = {}};
        br.elseTarget = il::BlockTarget{.block = bIterate, .args = {}};
        emitInst(ilFn, br);
        setCurrentBlock(bView);
        std::vector<il::ValueId> viewed = emitFirstElements(source, n, /*ofView=*/true, ilFn);
        viewed.push_back(emitConstUndefined(ilFn));
        viewed.push_back(constBool(true));
        enter(bJoin, std::move(viewed));
        setCurrentBlock(bIterate);
    }
    il::ValueId recId = ilFn.valueCount++;
    il::Instruction openInst;
    openInst.op = il::Op::IterOpen;
    openInst.type = il::Type::Dynamic;
    openInst.result = recId;
    openInst.operands = {source.id};
    openInst.span = at;
    emitInst(ilFn, openInst);
    if (simple) {
        std::vector<il::ValueId> none(n, emitConstUndefined(ilFn));
        none.push_back(recId);
        none.push_back(constBool(false));
        enter(bJoin, std::move(none));
        for (size_t i = 0; i < n; ++i) {
            walk.read.push_back(ilFn.valueCount++);
            ilFn.blocks[bJoin].params.push_back({walk.read.back(), il::Type::Dynamic});
        }
        recId = ilFn.valueCount++;
        ilFn.blocks[bJoin].params.push_back({recId, il::Type::Dynamic});
        walk.wasRead = ilFn.valueCount++;
        ilFn.blocks[bJoin].params.push_back({walk.wasRead, il::Type::Bool});
    }
    walk.record = recId;

    // What a target or a default runs can throw, or be left by a generator's
    // `return`: either closes the iterator (13.15.5.2 step 4). A step that
    // throws marks the record done, and the close is then nothing.
    const bool guarded = std::any_of(pattern.elements.begin(), pattern.elements.end(), [&](const auto& elem) {
        return elem.target || elem.defaultValue || elem.pattern || (!target.declare && !elem.name.empty());
    });
    const il::BlockId outerHandler = currentHandler_;
    il::BlockId bAfter = il::kNoBlock;
    il::BlockId bClose = il::kNoBlock;
    if (guarded) {
        bAfter = createBlock(ilFn);
        bClose = createBlock(ilFn);
        currentHandler_ = bClose;
        enter(createBlock(ilFn), {});
        cleanupStack_.push_back(
            CleanupFrame{CleanupKind::IteratorClose, recId, jumpStack_.size(), outerHandler, walk.wasRead});
    }

    bool sawRest = false;
    const bool lowered = lowerArrayPatternElements(pattern, walk, target, sawRest, ilFn);
    if (guarded) {
        cleanupStack_.pop_back();
        currentHandler_ = outerHandler;
    }
    if (!lowered) return false;
    if (guarded) {
        enter(bAfter, {});
        setCurrentBlock(bClose);
        il::Instruction take;
        take.op = il::Op::ExcTake;
        take.type = il::Type::Dynamic;
        take.result = ilFn.valueCount++;
        emitInst(ilFn, take);
        emitIterClose(recId, /*suppress=*/true, ilFn, /*isAsync=*/false, walk.wasRead);
        il::Instruction rethrow;
        rethrow.op = il::Op::Throw;
        rethrow.type = il::Type::Void;
        rethrow.result = il::kNoValue;
        rethrow.operands = {take.result};
        emitInst(ilFn, rethrow);
        setCurrentBlock(bAfter);
    }
    // 8.6.2 step 5: a pattern that stopped before the iterator was exhausted
    // closes it. A rest element drained it, so there is nothing left to close
    // — and every fast kind treats this as a no-op, so an array destructuring
    // pays one call and no user code.
    if (!sawRest) emitIterClose(recId, /*suppress=*/false, ilFn, /*isAsync=*/false, walk.wasRead);
    return true;
}

// Whether code of an iterator's could see that a pattern's names are written
// one by one: one of them is a closure's or the module's, or an element is a
// pattern of its own, which can throw and runs what it reads.
bool Lowerer::patternIsSeen(const ast::BindingPattern& pattern, const PatternTarget& target) const {
    return std::any_of(pattern.elements.begin(), pattern.elements.end(), [&](const auto& elem) {
        if (elem.pattern) return true;
        if (elem.name.empty()) return false;
        const auto bound = activeVarMap_.find(elem.name);
        if (!target.declare) {
            return bound == activeVarMap_.end() || varBindings_[bound->second].inEnv || varBindings_[bound->second].isConst;
        }
        if (functionEnvScope_ != SIZE_MAX && envScopes_[functionEnvScope_].slotOf.contains(elem.name)) return true;
        return envScopes_.size() > functionEnvBase_ && envScopes_.back().slotOf.contains(elem.name);
    });
}

// The elements in order, read off the open record, or read before.
bool Lowerer::lowerArrayPatternElements(const ast::BindingPattern& pattern, const PatternWalk& walk,
                                        const PatternTarget& target, bool& sawRest, il::Function& ilFn) {
    for (size_t i = 0; i < pattern.elements.size(); ++i) {
        const auto& elem = pattern.elements[i];

        // 13.15.5.5 step 1: the target's reference is evaluated before the
        // iterator is stepped for it.
        std::optional<PropertyReference> ref;
        if (elem.target) {
            ref = lowerPatternReference(*elem.target, ilFn);
            if (!ref) return false;
        }

        const il::ValueId recId = walk.record;
        il::ValueId readId = il::kNoValue;
        il::BlockId bBound = il::kNoBlock;
        if (walk.wasRead != il::kNoValue) {
            const il::BlockId bStep = createBlock(ilFn);
            bBound = createBlock(ilFn);
            il::Instruction br;
            br.op = il::Op::Branch;
            br.type = il::Type::Void;
            br.operands = {walk.wasRead};
            br.target = il::BlockTarget{.block = bBound, .args = {walk.read[i]}};
            br.elseTarget = il::BlockTarget{.block = bStep, .args = {}};
            emitInst(ilFn, br);
            setCurrentBlock(bStep);
        }
        if (elem.isRest) {
            // Everything the cursor has left, as one fresh array.
            readId = ilFn.valueCount++;
            il::Instruction restInst;
            restInst.op = il::Op::IterRest;
            restInst.type = il::Type::Dynamic;
            restInst.result = readId;
            restInst.operands = {recId};
            emitInst(ilFn, restInst);
            sawRest = true;
        } else {
            readId = emitIteratorElement(recId, elem, ilFn);
        }
        if (bBound != il::kNoBlock) {
            il::Instruction jump;
            jump.op = il::Op::Jump;
            jump.type = il::Type::Void;
            jump.target = il::BlockTarget{.block = bBound, .args = {readId}};
            emitInst(ilFn, jump);
            readId = ilFn.valueCount++;
            ilFn.blocks[bBound].params.push_back({readId, il::Type::Dynamic});
            setCurrentBlock(bBound);
        }

        Value value{readId, il::Type::Dynamic};
        if (elem.defaultValue) {
            auto withDefault = emitDefaultIfUndefined(
                value, *elem.defaultValue, elem.pattern ? std::string{} : elem.name, ilFn);
            if (!withDefault) return false;
            value = *withDefault;
        }
        if (elem.pattern) {
            if (!lowerPattern(*elem.pattern, value, target, ilFn)) return false;
        } else if (ref) {
            if (!writeReference(*ref, boxValueIfNeeded(value, ilFn), ilFn)) return false;
        } else if (!elem.name.empty()) {
            if (!bindPatternName(elem.name, value, target, elem.span, ilFn)) return false;
        }
        if (elem.isRest) break;
    }
    return true;
}

// `{ x, y: renamed, z = 5, [k]: c,...others }`. Read by key, so each element is
// an ordinary property read — the same PropGet a `.x` would emit, computed keys
// taking the element path exactly as they do in an object literal.
bool Lowerer::lowerObjectPattern(const ast::BindingPattern& pattern, Value source,
                                 const PatternTarget& target, il::Function& ilFn) {
    bool hasRest = false;
    for (const auto& elem : pattern.elements) hasRest = hasRest || elem.isRest;

    // The keys a `...rest` must NOT copy. An array rather than a compile-time
    // list because a computed key is not known until the pattern runs, and
    // the two kinds of key have to end up in one place.
    Value excluded{il::kNoValue, il::Type::Dynamic};
    if (hasRest) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::CreateArray;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.immI32 = 0;
        emitInst(ilFn, inst);
        excluded = Value{res, il::Type::Dynamic};
    }

    for (const auto& elem : pattern.elements) {
        if (elem.isRest) {
            std::optional<PropertyReference> ref;
            if (elem.target) {
                ref = lowerPatternReference(*elem.target, ilFn);
                if (!ref) return false;
            }

            il::ValueId res = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::ObjectRest;
            inst.type = il::Type::Dynamic;
            inst.result = res;
            inst.operands = {source.id, excluded.id};
            emitInst(ilFn, inst);

            Value restVal{res, il::Type::Dynamic};
            if (elem.pattern) {
                if (!lowerPattern(*elem.pattern, restVal, target, ilFn)) return false;
            } else if (ref) {
                if (!writeReference(*ref, boxValueIfNeeded(restVal, ilFn), ilFn)) return false;
            } else if (!elem.name.empty()) {
                if (!bindPatternName(elem.name, restVal, target, elem.span, ilFn)) {
                    return false;
                }
            }
            break;
        }

        il::ValueId readId = ilFn.valueCount++;
        il::Instruction readInst;
        if (elem.keyExpr) {
            auto keyOpt = lowerExpr(*elem.keyExpr, ilFn);
            if (!keyOpt) return false;
            // 13.2.5.5: a computed name is a property key once it is evaluated.
            const Value keyBoxed = emitReferenceKey(source, *keyOpt, ilFn);
            readInst.op = il::Op::ElemGet;
            readInst.operands = {source.id, keyBoxed.id};
            if (hasRest) emitContainerOp(il::Op::ArrayAppend, excluded, keyBoxed, ilFn);
        } else {
            readInst.op = il::Op::PropGet;
            readInst.operands = {source.id};
            readInst.keyIndex = getKeyConstantIndex(elem.key);
            readInst.icIndex = icSiteCounter_++;
            if (hasRest) {
                il::ValueId keyStr = ilFn.valueCount++;
                il::Instruction keyInst;
                keyInst.op = il::Op::Box;
                keyInst.type = il::Type::Dynamic;
                keyInst.boxType = il::Type::Str;
                keyInst.result = keyStr;
                keyInst.keyIndex = getKeyConstantIndex(elem.key);
                emitInst(ilFn, keyInst);
                emitContainerOp(il::Op::ArrayAppend, excluded,
                                Value{keyStr, il::Type::Dynamic}, ilFn);
            }
        }
        // 13.15.5.6 KeyedDestructuringAssignmentEvaluation step 1: the target's
        // reference is evaluated after the computed key above and before the
        // GetV below, so it is lowered between the two rather than at either.
        std::optional<PropertyReference> ref;
        if (elem.target) {
            ref = lowerPatternReference(*elem.target, ilFn);
            if (!ref) return false;
        }

        readInst.type = il::Type::Dynamic;
        readInst.result = readId;
        emitInst(ilFn, readInst);

        Value value{readId, il::Type::Dynamic};
        if (elem.defaultValue) {
            auto withDefault = emitDefaultIfUndefined(
                value, *elem.defaultValue, elem.pattern ? std::string{} : elem.name, ilFn);
            if (!withDefault) return false;
            value = *withDefault;
        }
        if (elem.pattern) {
            if (!lowerPattern(*elem.pattern, value, target, ilFn)) return false;
        } else if (ref) {
            if (!writeReference(*ref, boxValueIfNeeded(value, ilFn), ilFn)) return false;
        } else if (!bindPatternName(elem.name, value, target, elem.span, ilFn)) {
            return false;
        }
    }
    return true;
}

// `[a, b] = [b, a]`. The whole right side is evaluated BEFORE any target is
// written, which is what makes the swap a swap; the pattern walk below reads
// only the value it was handed.
std::optional<Lowerer::Value> Lowerer::lowerDestructuringAssign(
    const ast::DestructuringAssign* node, il::Function& ilFn) {
    auto valueOpt = lowerExpr(*node->value, ilFn);
    if (!valueOpt) return std::nullopt;
    Value boxed = boxValueIfNeeded(*valueOpt, ilFn);

    PatternTarget target;
    target.declare = false;
    if (!lowerPattern(*node->pattern, boxed, target, ilFn, nameSpan(*node->value))) return std::nullopt;
    // An assignment expression evaluates to the value assigned, which for a
    // destructuring assignment is the whole right-hand side.
    return boxed;
}

void Lowerer::emitContainerOp(il::Op op, Value container, Value value, il::Function& ilFn, Span at) {
    il::Instruction inst;
    inst.span = at;
    inst.op = op;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.operands = {container.id, boxValueIfNeeded(value, ilFn).id};
    emitInst(ilFn, inst);
}

void Lowerer::applyParamShape(const std::vector<ast::Param>& params, il::Function& fn) {
    fn.hasRestParam = !params.empty() && params.back().isRest;
    // Everything from the first optional parameter on may be omitted, and a
    // parameter after a defaulted one is optional too: the caller has no way
    // to skip the default and supply the later one.
    uint32_t required = 0;
    for (const auto& param : params) {
        if (param.defaultValue || param.isRest) break;
        required++;
    }
    fn.requiredArgs = required;
}

void Lowerer::addForwardedParams(const std::vector<ast::Param>& params, const std::vector<ast::StmtPtr>& body,
                                 il::Function& fn) {
    if (!fn.argumentsIsCount || !ast::forwardsArgumentsList(params, body)) return;
    for (size_t i = params.size(); i < il::Function::kForwardedArguments; ++i) {
        fn.params.push_back({"__fwd" + std::to_string(i), il::Type::Dynamic});
    }
}

bool Lowerer::listHasSpread(const std::vector<ast::ExprPtr>& list) {
    for (const auto& e : list) {
        if (ast::exactAs<const ast::SpreadElement*>(e.get()) != nullptr) return true;
    }
    return false;
}

bool Lowerer::argsTakeArrayPath(const std::vector<ast::ExprPtr>& args) {
    return args.size() > kFixedArgOperandLimit || listHasSpread(args);
}

Lowerer::Value Lowerer::emitValuesAsArray(const std::vector<il::ValueId>& values,
                                          il::Function& ilFn) {
    il::ValueId arr = ilFn.valueCount++;
    il::Instruction createInst;
    createInst.op = il::Op::CreateArray;
    createInst.type = il::Type::Dynamic;
    createInst.result = arr;
    createInst.immI32 = 0;
    emitInst(ilFn, createInst);
    Value container{arr, il::Type::Dynamic};
    for (il::ValueId v : values) {
        emitContainerOp(il::Op::ArrayAppend, container, Value{v, il::Type::Dynamic}, ilFn);
    }
    return container;
}

// The elements of a list, spreads expanded, as one array. This is what a call
// with a spread argument passes and what an array literal with one builds:
// the length is not known where the code is generated, so the container is
// grown rather than indexed.
std::optional<Lowerer::Value> Lowerer::lowerListToArray(const std::vector<ast::ExprPtr>& list,
                                                        il::Function& ilFn) {
    il::ValueId arr = ilFn.valueCount++;
    il::Instruction createInst;
    createInst.op = il::Op::CreateArray;
    createInst.type = il::Type::Dynamic;
    createInst.result = arr;
    createInst.immI32 = 0;
    emitInst(ilFn, createInst);
    Value container{arr, il::Type::Dynamic};

    for (const auto& elemPtr : list) {
        if (!elemPtr) {
            // A hole: the length, and no element.
            const auto length = [&](il::Op op, il::Type type, std::vector<il::ValueId> operands) {
                il::Instruction inst;
                inst.op = op;
                inst.type = type;
                inst.result = type == il::Type::Void ? il::kNoValue : ilFn.valueCount++;
                inst.operands = std::move(operands);
                inst.keyIndex = getKeyConstantIndex("length");
                inst.icIndex = icSiteCounter_++;
                if (op == il::Op::PropSet) inst.immI32 = il::kWriteStrict;
                emitInst(ilFn, inst);
                return Value{inst.result, type};
            };
            const Value was = unboxValueIfNeeded(length(il::Op::PropGet, il::Type::Dynamic, {arr}), il::Type::F64, ilFn);
            il::Instruction one;
            one.op = il::Op::ConstF64;
            one.type = il::Type::F64;
            one.result = ilFn.valueCount++;
            one.immF64 = 1;
            emitInst(ilFn, one);
            il::Instruction add;
            add.op = il::Op::Add;
            add.type = il::Type::F64;
            add.result = ilFn.valueCount++;
            add.operands = {was.id, one.result};
            emitInst(ilFn, add);
            length(il::Op::PropSet, il::Type::Void, {arr, boxValueIfNeeded(Value{add.result, il::Type::F64}, ilFn).id});
            continue;
        }
        const auto* spread = ast::exactAs<const ast::SpreadElement*>(elemPtr.get());
        const ast::Expr& source = spread ? *spread->argument : *elemPtr;
        auto valOpt = lowerExpr(source, ilFn);
        if (!valOpt) return std::nullopt;
        emitContainerOp(spread ? il::Op::ArraySpread : il::Op::ArrayAppend, container, *valOpt, ilFn,
                        spread ? nameSpan(source) : Span{});
    }
    return container;
}

// One parameter list, bound left to right into the function's own scope.
//
// The order is the semantics: `function later(a, b = a * 2)` needs `a` bound
// before `b`'s default runs, so a default is a piece of code evaluated in the
// parameter scope at CALL time and not a constant stored at definition.
//
// That code sees the parameters, those to its right uninitialized, and never
// the body's own declarations (10.2.11 steps 21 and 28): the body's slots of
// the shared record are out of sight while it is lowered.
bool Lowerer::lowerParamBindings(const std::vector<ast::Param>& params,
                                 const std::vector<ast::StmtPtr>& body, uint32_t paramBase,
                                 il::Function& ilFn) {
    const bool runsCode = std::any_of(params.begin(), params.end(),
                                      [](const ast::Param& p) { return p.defaultValue || p.pattern; });
    if (!runsCode) return bindParams(params, paramBase, ilFn);
    for (const ast::Param& p : params) {
        if (!p.name.empty()) pendingParams_.insert(p.name);
        if (p.pattern) {
            for (auto& name : ast::patternBoundNames(*p.pattern)) pendingParams_.insert(std::move(name));
        }
    }
    std::vector<std::pair<std::string, uint32_t>> hidden;
    if (functionEnvScope_ != SIZE_MAX) {
        auto& slotOf = envScopes_[functionEnvScope_].slotOf;
        const auto hide = [&](const std::vector<std::string>& names) {
            for (const std::string& name : names) {
                if (name == "arguments" || pendingParams_.contains(name)) continue;
                const auto it = slotOf.find(name);
                if (it == slotOf.end()) continue;
                hidden.emplace_back(*it);
                slotOf.erase(it);
            }
        };
        hide(ast::getScopeDeclarations(body));
        hide(ast::getHoistedVarDeclarations(body));
    }
    const bool bound = bindParams(params, paramBase, ilFn);
    for (auto& [name, slot] : hidden) envScopes_[functionEnvScope_].slotOf.emplace(std::move(name), slot);
    pendingParams_.clear();
    return bound;
}

// A read that always throws. The dead zone's own instruction needs a slot
// that holds the marker, so the read makes a record of one.
Lowerer::Value Lowerer::emitPendingParamRead(const std::string& name, Span span, il::Function& ilFn) {
    const il::ValueId record = emitEnvCreate(1, ilFn);
    il::Instruction mark;
    mark.op = il::Op::EnvInitTdz;
    mark.type = il::Type::Void;
    mark.result = il::kNoValue;
    mark.operands = {record};
    emitInst(ilFn, mark);
    il::Instruction read;
    read.op = il::Op::EnvGetTdz;
    read.type = il::Type::Dynamic;
    read.result = ilFn.valueCount++;
    read.operands = {record};
    read.keyIndex = getKeyConstantIndex(name);
    read.span = span;
    emitInst(ilFn, read);
    return Value{read.result, il::Type::Dynamic};
}

bool Lowerer::bindParams(const std::vector<ast::Param>& params, uint32_t paramBase, il::Function& ilFn) {
    for (uint32_t i = 0; i < params.size(); ++i) {
        const auto& param = params[i];
        const il::ValueId argId = i + paramBase;
        Value value{argId, ilFn.params[argId].type};

        // A rest parameter never takes a default and never omits: it arrives as
        // an array the calling convention built.
        if (param.defaultValue) {
            auto withDefault = emitDefaultIfUndefined(
                value, *param.defaultValue, param.pattern ? std::string{} : param.name, ilFn);
            if (!withDefault) return false;
            value = *withDefault;
        }

        if (param.pattern) {
            PatternTarget target;
            target.declare = true;
            target.isLet = false;  // a parameter binding is neither let nor var
            if (!lowerPattern(*param.pattern, value, target, ilFn)) return false;
            continue;
        }

        if (!declareVariable(param.name, value.type, /*isConst=*/false, /*isLet=*/false,
                             /*isVar=*/false, /*isInitialized=*/true, value.id, param.span)) {
            return false;
        }
        // A captured parameter arrives in a register; copy it into its
        // environment slot so closures see the same binding.
        VarBinding& bound = varBindings_[activeVarMap_[param.name]];
        if (bound.inEnv) {
            emitEnvSet(envDepthOf(bound.envScopeIndex), bound.envSlot, value, ilFn);
        }
    }
    return true;
}

}  // namespace bronze::lower
