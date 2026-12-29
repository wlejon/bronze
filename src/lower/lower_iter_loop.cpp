// The two loops that walk a container: `for-of` over an ITERATOR, and `for-in`
// over the key snapshot the runtime builds for it.
//
// They share one lowering, which is the point of snapshotting the keys: once
// `for-in`'s subject is an array of strings, the two statements differ in
// nothing but the value handed to the walk. Everything below — the four-block
// shape, the per-iteration binding, the close-on-abrupt-exit handler — is
// written once.

#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "ast/assigned.h"
#include "ast/ast.h"
#include "ast/queries.h"
#include "lower/lowerer.h"

namespace bronze::lower {

// The same four-block shape as `for`, with two differences.
//
// The cursor is not a block parameter. The first for-of threaded an index
// through every block and every edge, because the walk WAS an index; the
// iteration record holds it now, so the loop carries nothing but its source
// bindings and `continue` has nothing extra to hand over.
//
// The head binding is per-iteration BY DEFINITION. It is declared inside the
// body's scope, which is entered once per iteration, so a closure over it
// captures that iteration's value — free here, because there is no binding
// outside the body to share. `for (let i = ...)` has one, and so has to build
// the copies explicitly (14.7.4.9, see lowerForStmt).
//
// The fifth block is the one this doc's chunk adds: a handler that closes the
// iterator when the body throws. It costs a block per loop in the IL and
// nothing on the path that does not throw: the body's calls unwind to this
// block instead of out of the function.
bool Lowerer::lowerIteratorLoop(const ast::Stmt& loopStmt, Value iterVal,
                                const std::string& headName,
                                const ast::BindingPattern* headPattern, bool isConst, bool isLet,
                                const std::vector<ast::StmtPtr>& body,
                                il::Function& ilFn, bool isAwait, il::ValueId forInObj,
                                il::ValueId forInGuard) {
    const std::string label = takePendingLabel();

    // AN ARRAY IS WALKED BY INDEX. A plain array (`is.plain_array`: the
    // bare array shape, so its `[Symbol.iterator]` is %Array.prototype.values%
    // and that iterator's `next` the intrinsic, both frozen) is stepped as the
    // array iterator steps it — `index < length` asked again each time, then
    // Get(array, index) — with the index a value of the loop instead of a
    // field of an iteration record: no record is opened, the step is a compare
    // and the read an inline element load. The question is asked ONCE, where
    // GetIterator would have read the method; a named property the body gives the array
    // later changes nothing, as it would not for an iterator already made.
    // There is nothing to close: an array iterator has no `return`.
    // Everything else opens a record, in the same loop: each of the step and
    // the value is a branch on the one answer.
    //
    // SO IS A TYPED ARRAY whose family is pristine (`is.typed_array`), its
    // iterator being the same %ArrayIteratorPrototype%'s. One thing differs: a
    // step past the end of a view that has lost its buffer raises. Such a view
    // has length 0, so a walk that ends on that opens the iterator after all,
    // whose first step raises it.
    const bool indexed = !isAwait;
    const bool maybeView = indexed && forInObj == il::kNoValue;
    il::ValueId isViewVal = il::kNoValue;
    il::ValueId isArrVal = il::kNoValue;
    il::ValueId recVal = il::kNoValue;
    const auto jumpTo = [&](il::BlockId block, std::vector<il::ValueId> args) {
        il::Instruction j;
        j.op = il::Op::Jump;
        j.type = il::Type::Void;
        j.result = il::kNoValue;
        j.target = il::BlockTarget{.block = block, .args = std::move(args)};
        emitInst(ilFn, j);
    };
    const auto branchOnKind = [&](il::BlockId onArray, il::BlockId onRecord) {
        il::Instruction br;
        br.op = il::Op::Branch;
        br.type = il::Type::Void;
        br.result = il::kNoValue;
        br.operands = {isArrVal};
        br.target = il::BlockTarget{.block = onArray, .args = {}};
        br.elseTarget = il::BlockTarget{.block = onRecord, .args = {}};
        emitInst(ilFn, br);
    };
    if (indexed) {
        const auto ask = [&](il::Op op, int32_t imm) {
            il::Instruction test;
            test.op = op;
            test.type = il::Type::Bool;
            test.result = ilFn.valueCount++;
            test.operands = {iterVal.id};
            test.immI32 = imm;
            emitInst(ilFn, test);
            return test.result;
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
        isArrVal = ask(il::Op::IsPlainArray, 0);
        const il::BlockId bArray = createBlock(ilFn);
        const il::BlockId bAskView = maybeView ? createBlock(ilFn) : il::kNoBlock;
        const il::BlockId bView = maybeView ? createBlock(ilFn) : il::kNoBlock;
        const il::BlockId bOpen = createBlock(ilFn);
        const il::BlockId bJoin = createBlock(ilFn);
        // The join's parameters: the record, whether the walk is by index,
        // whether what it walks is a view.
        const auto join = [&](il::ValueId record, bool byIndex, bool view) {
            if (!maybeView) return jumpTo(bJoin, {record});
            jumpTo(bJoin, {record, constBool(byIndex), constBool(view)});
        };
        branchOnKind(bArray, maybeView ? bAskView : bOpen);
        setCurrentBlock(bArray);
        join(emitConstUndefined(ilFn), true, false);
        if (maybeView) {
            setCurrentBlock(bAskView);
            isArrVal = ask(il::Op::IsTypedArray, il::kTypedArrayAnyKind | il::kTypedArrayPristineLength);
            branchOnKind(bView, bOpen);
            setCurrentBlock(bView);
            join(emitConstUndefined(ilFn), true, true);
        }
        setCurrentBlock(bOpen);
        const il::ValueId opened = ilFn.valueCount++;
        il::Instruction openInst;
        openInst.op = il::Op::IterOpen;
        openInst.type = il::Type::Dynamic;
        openInst.result = opened;
        openInst.operands = {iterVal.id};
        if (const auto* forOf = ast::exactAs<const ast::ForOfStmt*>(&loopStmt)) openInst.span = nameSpan(*forOf->iterable);
        emitInst(ilFn, openInst);
        join(opened, false, false);
        // The record, or `undefined` on the array's side, where nothing reads it.
        recVal = ilFn.valueCount++;
        ilFn.blocks[bJoin].params.push_back({recVal, il::Type::Dynamic});
        if (maybeView) {
            isArrVal = ilFn.valueCount++;
            ilFn.blocks[bJoin].params.push_back({isArrVal, il::Type::Bool});
            isViewVal = ilFn.valueCount++;
            ilFn.blocks[bJoin].params.push_back({isViewVal, il::Type::Bool});
        }
        setCurrentBlock(bJoin);
    } else {
        recVal = ilFn.valueCount++;
        il::Instruction openInst;
        openInst.op = il::Op::AsyncIterOpen;
        openInst.type = il::Type::Dynamic;
        openInst.result = recVal;
        openInst.operands = {iterVal.id};
        if (const auto* forOf = ast::exactAs<const ast::ForOfStmt*>(&loopStmt)) openInst.span = nameSpan(*forOf->iterable);
        emitInst(ilFn, openInst);
    }

    const auto loopParams = collectLoopParams(loopStmt, ast::getAssignedNames(loopStmt));
    std::vector<std::string> loopVars;
    for (const auto& param : loopParams) loopVars.push_back(param.name);

    // Created BEFORE the handler moves, so that code after the loop, and the
    // close handler itself, both run under the ENCLOSING handler: an
    // exception raised by `iter.close` propagates outward rather than back
    // into the block that is already unwinding.
    const il::BlockId outerHandler = currentHandler_;
    il::BlockId bExit = createBlock(ilFn);
    il::BlockId bClose = createBlock(ilFn);

    // An iterator whose own step fails is not closed (7.4.9 is reached only
    // from the body). A sync step's failure marks its record done, which the
    // close then sees; an async step fails in this code, once awaited, so all
    // of it, up to the value's read, stands under the enclosing handler.
    currentHandler_ = isAwait ? outerHandler : bClose;
    il::BlockId bHeader = createBlock(ilFn);
    il::BlockId bBody = createBlock(ilFn);
    currentHandler_ = bClose;
    il::BlockId bUpdate = createBlock(ilFn);

    auto headerParamMap = addLoopBlockParams(loopParams, bHeader, ilFn);
    // The array walk's index: the header's last parameter, after the source
    // bindings (collectEdgeArgs pairs those by position). An i32 read as
    // unsigned, which holds the index of any element an array can have
    // (opt/redundancy unsigned_index.cpp makes the i32 of it again).
    il::ValueId indexVal = il::kNoValue;
    const auto i32Const = [&](int32_t v) {
        const il::ValueId id = ilFn.valueCount++;
        il::Instruction c;
        c.op = il::Op::ConstI32;
        c.type = il::Type::I32;
        c.result = id;
        c.immI32 = v;
        emitInst(ilFn, c);
        return id;
    };
    const auto f64Const = [&](double v) {
        const il::ValueId id = ilFn.valueCount++;
        il::Instruction c;
        c.op = il::Op::ConstF64;
        c.type = il::Type::F64;
        c.result = id;
        c.immF64 = v;
        emitInst(ilFn, c);
        return id;
    };
    const auto indexNumber = [&] {
        il::Instruction u;
        u.op = il::Op::UShr;
        u.type = il::Type::F64;
        u.result = ilFn.valueCount++;
        u.operands = {indexVal, i32Const(0)};
        emitInst(ilFn, u);
        return u.result;
    };
    const auto readLength = [&] {
        const il::ValueId lenVal = ilFn.valueCount++;
        il::Instruction lenInst;
        lenInst.op = il::Op::PropGet;
        lenInst.type = il::Type::Dynamic;
        lenInst.result = lenVal;
        lenInst.keyIndex = getKeyConstantIndex("length");
        lenInst.icIndex = icSiteCounter_++;
        lenInst.immI32 = il::kPropGetArrayLength;
        lenInst.operands = {iterVal.id};
        emitInst(ilFn, lenInst);
        return unboxValueIfNeeded(Value{lenVal, il::Type::Dynamic}, il::Type::F64, ilFn);
    };
    {
        std::vector<il::ValueId> entryArgs = collectEdgeArgs(loopVars, bHeader, ilFn);
        if (indexed) {
            indexVal = ilFn.valueCount++;
            ilFn.blocks[bHeader].params.push_back({indexVal, il::Type::I32});
            entryArgs.push_back(i32Const(0));
        }
        jumpTo(bHeader, std::move(entryArgs));
    }

    setCurrentBlock(bHeader);
    bindLoopBlockParams(loopParams, headerParamMap);

    il::ValueId moreVal = il::kNoValue;
    Value asyncIterResult{il::kNoValue, il::Type::Dynamic};
    if (isAwait) {
        currentHandler_ = outerHandler;
        il::ValueId nextPromiseVal = ilFn.valueCount++;
        il::Instruction nextInst;
        nextInst.op = il::Op::AsyncIterNext;
        nextInst.type = il::Type::Dynamic;
        nextInst.result = nextPromiseVal;
        nextInst.operands = {recVal};
        emitInst(ilFn, nextInst);

        auto awaitResult = lowerAwaitValue(Value{nextPromiseVal, il::Type::Dynamic},
                                           loopStmt.span, ilFn);
        if (!awaitResult) return false;
        // 14.7.5.6 step 6.c: what it resolved to must be an object.
        const il::ValueId checkMode = ilFn.valueCount++;
        il::Instruction checkConst;
        checkConst.op = il::Op::ConstI32;
        checkConst.type = il::Type::I32;
        checkConst.result = checkMode;
        checkConst.immI32 = BRONZE_ABI_DELEGATE_CHECK;
        emitInst(ilFn, checkConst);
        const Value boxedCheck = boxValueIfNeeded(Value{checkMode, il::Type::I32}, ilFn);
        il::Instruction check;
        check.op = il::Op::IterDelegate;
        check.type = il::Type::Dynamic;
        check.result = ilFn.valueCount++;
        check.operands = {recVal, boxedCheck.id, awaitResult->id};
        emitInst(ilFn, check);
        asyncIterResult = Value{check.result, il::Type::Dynamic};

        const uint32_t doneIdx = getKeyConstantIndex("done");
        il::ValueId doneVal = ilFn.valueCount++;
        il::Instruction getDone;
        getDone.op = il::Op::PropGet;
        getDone.type = il::Type::Dynamic;
        getDone.result = doneVal;
        getDone.keyIndex = doneIdx;
        getDone.icIndex = icSiteCounter_++;
        getDone.operands = {asyncIterResult.id};
        emitInst(ilFn, getDone);

        Value doneBool = lowerConditionFromVal(Value{doneVal, il::Type::Dynamic}, ilFn);
        Value notDone = emitLogicalNot(doneBool, ilFn);
        moreVal = notDone.id;
    } else {
        const il::BlockId bArrayStep = createBlock(ilFn);
        const il::BlockId bRecordStep = createBlock(ilFn);
        const il::BlockId bTest = createBlock(ilFn);
        branchOnKind(bArrayStep, bRecordStep);

        setCurrentBlock(bArrayStep);
        const Value lenNum = readLength();
        const il::ValueId indexNum = indexNumber();
        const il::ValueId inRange = ilFn.valueCount++;
        il::Instruction lt;
        lt.op = il::Op::CmpLt;
        lt.type = il::Type::Bool;
        lt.result = inRange;
        lt.operands = {indexNum, lenNum.id};
        emitInst(ilFn, lt);
        jumpTo(bTest, {inRange});

        setCurrentBlock(bRecordStep);
        const il::ValueId stepped = ilFn.valueCount++;
        il::Instruction stepInst;
        stepInst.op = il::Op::IterStep;
        stepInst.type = il::Type::Bool;
        stepInst.result = stepped;
        stepInst.operands = {recVal};
        emitInst(ilFn, stepInst);
        jumpTo(bTest, {stepped});

        moreVal = ilFn.valueCount++;
        ilFn.blocks[bTest].params.push_back({moreVal, il::Type::Bool});
        setCurrentBlock(bTest);
    }

    // The exit block carries the loop variables only: `break` reaches it from
    // the body and has nothing else to hand over.
    auto exitParamMap = addLoopBlockParams(loopParams, bExit, ilFn);
    il::BlockTarget done{.block = bExit, .args = collectEdgeArgs(loopVars, bExit, ilFn)};
    il::BlockId bDone = il::kNoBlock, bAskEnd = il::kNoBlock, bRaise = il::kNoBlock;
    if (maybeView) {
        // Under the enclosing handler: a failing step closes nothing.
        currentHandler_ = outerHandler;
        bDone = createBlock(ilFn);
        bAskEnd = createBlock(ilFn);
        bRaise = createBlock(ilFn);
        currentHandler_ = bClose;
    }

    il::Instruction brInst;
    brInst.op = il::Op::Branch;
    brInst.type = il::Type::Void;
    brInst.result = il::kNoValue;
    brInst.operands = {moreVal};
    brInst.target = il::BlockTarget{.block = bBody, .args = {}};
    brInst.elseTarget = maybeView ? il::BlockTarget{.block = bDone, .args = {}} : done;
    emitInst(ilFn, brInst);
    if (maybeView) {
        const auto branch = [&](il::ValueId cond, il::BlockId then) {
            il::Instruction br;
            br.op = il::Op::Branch;
            br.type = il::Type::Void;
            br.operands = {cond};
            br.target = il::BlockTarget{.block = then, .args = {}};
            br.elseTarget = done;
            emitInst(ilFn, br);
        };
        setCurrentBlock(bDone);
        branch(isViewVal, bAskEnd);
        setCurrentBlock(bAskEnd);
        const Value end = readLength();
        il::Instruction none;
        none.op = il::Op::CmpEq;
        none.type = il::Type::Bool;
        none.result = ilFn.valueCount++;
        none.operands = {end.id, f64Const(0.0)};
        emitInst(ilFn, none);
        branch(none.result, bRaise);
        setCurrentBlock(bRaise);
        il::Instruction open;
        open.op = il::Op::IterOpen;
        open.type = il::Type::Dynamic;
        open.result = ilFn.valueCount++;
        open.operands = {iterVal.id};
        emitInst(ilFn, open);
        il::Instruction step;
        step.op = il::Op::IterStep;
        step.type = il::Type::Bool;
        step.result = ilFn.valueCount++;
        step.operands = {open.result};
        emitInst(ilFn, step);
        jumpTo(done.block, done.args);
    }

    auto updateParamMap = addLoopBlockParams(loopParams, bUpdate, ilFn);

    setCurrentBlock(bBody);
    il::ValueId elemVal;
    if (isAwait) {
        const uint32_t valIdx = getKeyConstantIndex("value");
        elemVal = ilFn.valueCount++;
        il::Instruction getVal;
        getVal.op = il::Op::PropGet;
        getVal.type = il::Type::Dynamic;
        getVal.result = elemVal;
        getVal.keyIndex = valIdx;
        getVal.icIndex = icSiteCounter_++;
        getVal.operands = {asyncIterResult.id};
        emitInst(ilFn, getVal);
        openBlockUnderHandler(bClose, ilFn);
    } else {
        const il::BlockId bArrayValue = createBlock(ilFn);
        const il::BlockId bRecordValue = createBlock(ilFn);
        const il::BlockId bValue = createBlock(ilFn);
        branchOnKind(bArrayValue, bRecordValue);

        setCurrentBlock(bArrayValue);
        const Value indexBoxed = boxValueIfNeeded(Value{indexNumber(), il::Type::F64}, ilFn);
        const il::ValueId readVal = ilFn.valueCount++;
        il::Instruction getInst;
        getInst.op = il::Op::ElemGet;
        getInst.type = il::Type::Dynamic;
        getInst.result = readVal;
        getInst.operands = {iterVal.id, indexBoxed.id};
        getInst.immI32 = il::kElemFlagArrayReceiver | il::kElemFlagProvenIntegralIndex;
        emitInst(ilFn, getInst);
        jumpTo(bValue, {readVal});

        setCurrentBlock(bRecordValue);
        const il::ValueId stepValue = ilFn.valueCount++;
        il::Instruction valueInst;
        valueInst.op = il::Op::IterValue;
        valueInst.type = il::Type::Dynamic;
        valueInst.result = stepValue;
        valueInst.operands = {recVal};
        emitInst(ilFn, valueInst);
        jumpTo(bValue, {stepValue});

        elemVal = ilFn.valueCount++;
        ilFn.blocks[bValue].params.push_back({elemVal, il::Type::Dynamic});
        setCurrentBlock(bValue);
    }

    // for-in's deletion check (rt_enumerate.cpp): while the thread's removal
    // count is the one the snapshot was taken at, nothing can have removed
    // the key, and the body runs; otherwise `forin.live` asks, and a key no
    // longer there goes on to the next as a `continue` would. The visiting
    // side costs a TLS load, a compare and a branch.
    if (forInObj != il::kNoValue) {
        const il::BlockId bAsk = createBlock(ilFn);
        const il::BlockId bVisit = createBlock(ilFn);
        const il::ValueId same = ilFn.valueCount++;
        il::Instruction eq;
        eq.op = il::Op::ForInSame;
        eq.type = il::Type::Bool;
        eq.result = same;
        eq.operands = {forInGuard};
        emitInst(ilFn, eq);
        il::Instruction br;
        br.op = il::Op::Branch;
        br.type = il::Type::Void;
        br.result = il::kNoValue;
        br.operands = {same};
        br.target = il::BlockTarget{.block = bVisit, .args = {}};
        br.elseTarget = il::BlockTarget{.block = bAsk, .args = {}};
        emitInst(ilFn, br);

        setCurrentBlock(bAsk);
        const il::ValueId live = ilFn.valueCount++;
        il::Instruction ask;
        ask.op = il::Op::ForInLive;
        ask.type = il::Type::Bool;
        ask.result = live;
        ask.operands = {forInObj, elemVal};
        emitInst(ilFn, ask);
        il::Instruction skip;
        skip.op = il::Op::Branch;
        skip.type = il::Type::Void;
        skip.result = il::kNoValue;
        skip.operands = {live};
        skip.target = il::BlockTarget{.block = bVisit, .args = {}};
        skip.elseTarget =
            il::BlockTarget{.block = bUpdate, .args = collectEdgeArgs(loopVars, bUpdate, ilFn)};
        emitInst(ilFn, skip);
        setCurrentBlock(bVisit);
    }

    // The jump target goes on FIRST and the cleanup second, so the cleanup's
    // recorded depth is inside this loop: a `break` here crosses it (and
    // closes the iterator) while a `continue` stops above it. That ordering
    // is the whole rule; see JumpTarget's two cleanup depths.
    JumpTarget ctx{JumpKind::Loop,  label,
                   bHeader,         bUpdate,
                   bExit,           loopVars,
                   cleanupStack_.size(), cleanupStack_.size()};
    jumpStack_.push_back(ctx);
    jumpStack_.back().scopeDepth = currentScopeDepth_;
    cleanupStack_.push_back(CleanupFrame{
        isAwait ? CleanupKind::AsyncIteratorClose : CleanupKind::IteratorClose, recVal,
        jumpStack_.size(), outerHandler, isArrVal});
    jumpStack_.back().cleanupDepthInBody = cleanupStack_.size();

    // A `let`/`const` head binding belongs to the body's scope, so it gets an
    // environment slot there when a closure captures it — one per iteration,
    // which is the whole of the language's rule for it. A `var` head is the
    // function's binding (hoisted with the function's other vars), so like a
    // head naming existing bindings it introduces nothing in this scope and
    // assigns the one binding every iteration and the code after the loop share.
    const bool isDecl = isConst || isLet;
    const std::vector<std::string> headNames =
        isDecl ? (headPattern ? ast::patternBoundNames(*headPattern)
                              : std::vector<std::string>{headName})
               : std::vector<std::string>{};
    enterScope(body, ilFn, headNames);
    bool bodyOk = true;
    const PatternTarget target{
        .declare = isDecl, .isConst = isConst, .isLet = isLet, .isVar = false};
    if (headPattern) {
        bodyOk = lowerPattern(*headPattern, Value{elemVal, il::Type::Dynamic}, target, ilFn);
    } else {
        bodyOk = bindPatternName(headName, Value{elemVal, il::Type::Dynamic}, target,
                                 loopStmt.span, ilFn);
    }

    std::vector<const ast::Stmt*> bodyStmts;
    for (const auto& s : body) bodyStmts.push_back(s.get());
    // Unwound on both paths, so that a failure inside the body cannot leave
    // this loop on either stack for a later `break` to find.
    if (bodyOk) bodyOk = lowerStmtList(bodyStmts, ilFn);
    exitScope();
    cleanupStack_.pop_back();
    jumpStack_.pop_back();
    if (!bodyOk) return false;

    if (!currentBlockIsTerminated(ilFn)) {
        il::Instruction toUpdate;
        toUpdate.op = il::Op::Jump;
        toUpdate.type = il::Type::Void;
        toUpdate.result = il::kNoValue;
        toUpdate.target =
            il::BlockTarget{.block = bUpdate, .args = collectEdgeArgs(loopVars, bUpdate, ilFn)};
        emitInst(ilFn, toUpdate);
    }

    setCurrentBlock(bUpdate);
    bindLoopBlockParams(loopParams, updateParamMap);
    {
        std::vector<il::ValueId> backArgs = collectEdgeArgs(loopVars, bHeader, ilFn);
        if (indexed) {
            const il::ValueId one = i32Const(1);
            const il::ValueId next = ilFn.valueCount++;
            il::Instruction inc;
            inc.op = il::Op::Add;
            inc.type = il::Type::I32;
            inc.result = next;
            inc.operands = {indexVal, one};
            emitInst(ilFn, inc);
            backArgs.push_back(next);
        }
        jumpTo(bHeader, std::move(backArgs));
    }

    // The throw path (ECMA-262 7.4.9 with a throw completion). It takes the
    // thrown value, closes the iterator with errors from `return` SUPPRESSED —
    // step 6 keeps the original completion — and re-raises. It reads no
    // binding, which is what lets it take no parameters even though it is
    // entered from an arbitrary point in the body.
    currentHandler_ = outerHandler;
    setCurrentBlock(bClose);
    il::ValueId pending = ilFn.valueCount++;
    il::Instruction take;
    take.op = il::Op::ExcTake;
    take.type = il::Type::Dynamic;
    take.result = pending;
    emitInst(ilFn, take);
    emitIterClose(recVal, /*suppress=*/true, ilFn, isAwait, isArrVal);
    il::Instruction rethrow;
    rethrow.op = il::Op::Throw;
    rethrow.type = il::Type::Void;
    rethrow.result = il::kNoValue;
    rethrow.operands = {pending};
    emitInst(ilFn, rethrow);

    setCurrentBlock(bExit);
    bindLoopBlockParams(loopParams, exitParamMap);
    return true;
}

// What a loop walks, evaluated where the names its head declares are in their
// dead zone (14.7.5.6 step 2): `for (const x of x)` reads its own `x`.
template <typename Loop, typename Evaluate>
std::optional<Lowerer::Value> Lowerer::lowerLoopSubject(const Loop& loop, const ast::Expr& subject,
                                                        il::Function& ilFn, Evaluate&& evaluate) {
    std::vector<std::string> dead;
    bool lexical = loop.isConst || loop.isLet;
    if constexpr (requires { loop.isUsing; }) lexical = lexical || loop.isUsing || loop.isAwaitUsing;
    if (lexical) {
        const std::vector<std::string> names =
            loop.pattern ? ast::patternBoundNames(*loop.pattern) : std::vector<std::string>{loop.name};
        const std::unordered_set<std::string> used = ast::getReferencedNames(subject);
        for (const std::string& name : names) {
            if (used.contains(name)) dead.push_back(name);
        }
    }
    if (dead.empty()) return evaluate();
    enterScope({}, ilFn, {}, dead);
    auto value = evaluate();
    exitScope();
    return value;
}

bool Lowerer::lowerForOfStmt(const ast::ForOfStmt* forOf, il::Function& ilFn) {
    const std::string label = takePendingLabel();
    enterScope();
    Value iterVal{il::kNoValue, il::Type::Dynamic};
    // `for (const k of Object.keys(obj))` with unshadowed `Object`: emit a
    // non-escaping own-keys snapshot (`forin.keys.own`), which caches a bare
    // key array per tree shape when `Object.keys` and plain array iteration
    // are pristine, and falls back to `Object.keys(obj)` otherwise.
    bool loweredObjectKeys = false;
    if (!forOf->isAwait) {
        if (const auto* call = ast::exactAs<const ast::Call*>(forOf->iterable.get());
            call && !call->optional && call->args.size() == 1 &&
            ast::exactAs<const ast::SpreadElement*>(call->args[0].get()) == nullptr) {
            if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(call->callee.get());
                mem && !mem->optional && mem->property == "keys") {
                if (const auto* base = ast::exactAs<const ast::Ident*>(mem->object.get());
                    base && base->name == "Object" && !activeVarMap_.contains("Object") &&
                    !functionIndices_.contains("Object") && !hostGlobals_.contains("Object") &&
                    isProvidedGlobal("Object")) {
                    uint32_t depth = 0;
                    uint32_t index = 0;
                    if (currentEnvValue_ == il::kNoValue ||
                        !findEnclosingEnvVar("Object", depth, index)) {
                        auto ctorOpt = lowerExpr(*mem->object, ilFn);
                        if (!ctorOpt) return false;
                        const Value ctorVal = boxValueIfNeeded(*ctorOpt, ilFn);
                        auto argOpt = lowerLoopSubject(*forOf, *call->args[0], ilFn, [&] { return lowerExpr(*call->args[0], ilFn); });
                        if (!argOpt) return false;
                        const Value argVal = boxValueIfNeeded(*argOpt, ilFn);
                        const il::ValueId keysVal = ilFn.valueCount++;
                        il::Instruction keysInst;
                        keysInst.op = il::Op::ForInKeys;
                        keysInst.type = il::Type::Dynamic;
                        keysInst.result = keysVal;
                        keysInst.immI32 = il::kForInOwnKeysForOf;
                        keysInst.operands = {argVal.id, ctorVal.id};
                        emitInst(ilFn, keysInst);
                        iterVal = Value{keysVal, il::Type::Dynamic};
                        loweredObjectKeys = true;
                    }
                }
            }
        }
    }
    if (!loweredObjectKeys) {
        auto iterOpt = lowerLoopSubject(*forOf, *forOf->iterable, ilFn, [&] { return lowerExpr(*forOf->iterable, ilFn); });
        if (!iterOpt) return false;
        iterVal = boxValueIfNeeded(*iterOpt, ilFn);
    }
    pendingLabel_ = label;
    if (!lowerIteratorLoop(*forOf, iterVal, forOf->name, forOf->pattern.get(), forOf->isConst,
                           forOf->isLet, forOf->body, ilFn, forOf->isAwait)) {
        return false;
    }
    exitScope();
    return true;
}

// The whole of for-in that is not for-of: the subject of the walk is not the
// object but the ARRAY OF KEYS the runtime builds from it, own and inherited,
// enumerable only, each key once.
//
// That one instruction is also where `for (const k in null)` becomes a no-op
// rather than an error: ECMA-262 14.7.5.5 returns an empty completion for
// null and undefined, so the runtime hands back an empty array and the loop
// runs zero times without lowering needing to know it might.
bool Lowerer::lowerForInStmt(const ast::ForInStmt* forIn, il::Function& ilFn) {
    const std::string label = takePendingLabel();
    enterScope();
    auto objOpt = lowerLoopSubject(*forIn, *forIn->object, ilFn, [&] { return lowerExpr(*forIn->object, ilFn); });
    if (!objOpt) return false;
    const Value objVal = boxValueIfNeeded(*objOpt, ilFn);

    il::ValueId keysVal = ilFn.valueCount++;
    il::Instruction keysInst;
    keysInst.op = il::Op::ForInKeys;
    keysInst.type = il::Type::Dynamic;
    keysInst.result = keysVal;
    keysInst.operands = {objVal.id};
    emitInst(ilFn, keysInst);
    // The removal count the snapshot was taken at, which `forin.keys` has
    // just left in the TLS block for this instruction to read.
    const il::ValueId guardVal = ilFn.valueCount++;
    il::Instruction guardInst;
    guardInst.op = il::Op::ForInGuard;
    guardInst.type = il::Type::F64;
    guardInst.result = guardVal;
    guardInst.operands = {keysVal};
    emitInst(ilFn, guardInst);

    pendingLabel_ = label;
    if (!lowerIteratorLoop(*forIn, Value{keysVal, il::Type::Dynamic}, forIn->name,
                           forIn->pattern.get(), forIn->isConst, forIn->isLet,
                           forIn->body, ilFn, /*isAwait=*/false, objVal.id, guardVal)) {
        return false;
    }
    exitScope();
    return true;
}

}  // namespace bronze::lower
