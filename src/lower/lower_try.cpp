// `try` / `catch` / `finally` and `throw`.
//
// Three ideas, in the order they depend on each other.
//
// The handler is a property of the BLOCK: `createBlock` stamps
// `currentHandler_` onto everything made inside a `try`, the backend makes the
// block's calls invokes that unwind to it, and nothing here emits a test. So a
// `try` body needs a
// block of its own — lowering cannot simply carry on in the block the statement
// was reached in, or the first `throw` in the body would take the ENCLOSING
// handler's edge.
//
// A handler block takes no parameters, because it is entered from an arbitrary
// point in the protected region. Every binding a handler could disagree about
// is in an environment record before lowering gets here, which is why the joins
// below are all parameterless.
//
// A `finally` body is lowered once. Whatever ends the `try` jumps to it with a
// completion record (6.2.4): a number that says how, and a value. The end of the
// body goes on by the number, to the statement after, a jump's target, the
// function's return, or the exception thrown again. A body that completes by
// itself does not reach its end, so `try { return 1 } finally { return 2 }`
// needs no rule. One copy for each way out would multiply where one `finally`
// stands in another.

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "ast/assigned.h"
#include "lower/lowerer.h"

namespace bronze::lower {

namespace {

il::Instruction jumpTo(il::BlockId target) {
    il::Instruction inst;
    inst.op = il::Op::Jump;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.target = il::BlockTarget{.block = target, .args = {}};
    return inst;
}

}  // namespace

bool Lowerer::lowerThrowStmt(const ast::ThrowStmt* throwStmt, il::Function& ilFn) {
    if (!throwStmt->value) {
        diags_.error(throwStmt->span, "internal: a throw with no expression");
        return false;
    }
    auto val = lowerExpr(*throwStmt->value, ilFn);
    if (!val) return false;
    // Any value is throwable — `throw "negative"` is legal JS and is what the
    // promoted oracle case does — so the operand is boxed like any other
    // dynamic value rather than checked for Error-ness.
    Value boxed = boxValueIfNeeded(*val, ilFn);

    il::Instruction inst;
    inst.op = il::Op::Throw;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.operands = {boxed.id};
    inst.span = throwStmt->span;
    emitInst(ilFn, inst);

    // Statements after a `throw` in the same list are unreachable and have
    // nowhere to go; a dead block gives them a home the verifier accepts.
    // Same shape as `emitJumpToTarget`'s.
    setCurrentBlock(createBlock(ilFn));
    return true;
}

size_t Lowerer::cleanupDepthForJump(size_t targetIndex) const {
    // A cleanup pushed when `jumpStack_` had size S is nested inside the
    // targets at indices 0..S-1, so a jump to index i crosses it exactly when
    // S > i. The stack is ordered, so the first crossing entry is the lowest
    // one that has to run.
    size_t depth = cleanupStack_.size();
    while (depth > 0 && cleanupStack_[depth - 1].jumpDepth > targetIndex) --depth;
    return depth;
}

void Lowerer::emitIterClose(il::ValueId record, bool suppress, il::Function& ilFn, bool isAsync,
                            il::ValueId noRecordIf) {
    if (!isAsync) {
        // A loop that walks a plain array by index opened no record
        // (lowerIteratorLoop), and an array iterator has nothing to close.
        il::BlockId after = il::kNoBlock;
        if (noRecordIf != il::kNoValue) {
            const il::BlockId close = createBlock(ilFn);
            after = createBlock(ilFn);
            il::Instruction br;
            br.op = il::Op::Branch;
            br.type = il::Type::Void;
            br.result = il::kNoValue;
            br.operands = {noRecordIf};
            br.target = il::BlockTarget{.block = after, .args = {}};
            br.elseTarget = il::BlockTarget{.block = close, .args = {}};
            emitInst(ilFn, br);
            setCurrentBlock(close);
        }
        il::Instruction inst;
        inst.op = il::Op::IterClose;
        inst.type = il::Type::Void;
        inst.result = il::kNoValue;
        inst.operands = {record};
        inst.immI32 = suppress ? 1 : 0;
        emitInst(ilFn, inst);
        if (after != il::kNoBlock) {
            il::Instruction j;
            j.op = il::Op::Jump;
            j.type = il::Type::Void;
            j.result = il::kNoValue;
            j.target = il::BlockTarget{.block = after, .args = {}};
            emitInst(ilFn, j);
            setCurrentBlock(after);
        }
        return;
    }
    il::ValueId closeRes = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::AsyncIterClose;
    inst.type = il::Type::Dynamic;
    inst.result = closeRes;
    inst.operands = {record};
    inst.immI32 = suppress ? 1 : 0;
    emitInst(ilFn, inst);

    il::ValueId isNullish = ilFn.valueCount++;
    il::Instruction nullish;
    nullish.op = il::Op::IsNullish;
    nullish.type = il::Type::Bool;
    nullish.result = isNullish;
    nullish.operands = {closeRes};
    emitInst(ilFn, nullish);

    const il::BlockId bAwait = createBlock(ilFn);
    const il::BlockId bDone = createBlock(ilFn);
    il::Instruction br;
    br.op = il::Op::Branch;
    br.type = il::Type::Void;
    br.result = il::kNoValue;
    br.operands = {isNullish};
    br.target = il::BlockTarget{.block = bDone, .args = {}};
    br.elseTarget = il::BlockTarget{.block = bAwait, .args = {}};
    emitInst(ilFn, br);

    setCurrentBlock(bAwait);
    const auto awaited = lowerAwaitValue(Value{closeRes, il::Type::Dynamic}, Span{}, ilFn);
    // 7.4.13 step 7: what `return` came to must be an object, unless a throw is on its way.
    if (awaited && !suppress) emitIterResultCheck(record, *awaited, Span{}, ilFn);
    emitInst(ilFn, jumpTo(bDone));

    setCurrentBlock(bDone);
}

// An awaited iterator result, or a TypeError where it is no object.
Lowerer::Value Lowerer::emitIterResultCheck(il::ValueId record, Value result, Span span, il::Function& ilFn) {
    il::Instruction mode;
    mode.op = il::Op::ConstI32;
    mode.type = il::Type::I32;
    mode.result = ilFn.valueCount++;
    mode.immI32 = BRONZE_ABI_DELEGATE_CHECK;
    emitInst(ilFn, mode);
    const Value boxed = boxValueIfNeeded(Value{mode.result, il::Type::I32}, ilFn);
    il::Instruction check;
    check.op = il::Op::IterDelegate;
    check.type = il::Type::Dynamic;
    check.result = ilFn.valueCount++;
    check.operands = {record, boxed.id, result.id};
    check.span = span;
    emitInst(ilFn, check);
    return Value{check.result, il::Type::Dynamic};
}

void Lowerer::openBlockUnderHandler(il::BlockId handler, il::Function& ilFn) {
    currentHandler_ = handler;
    const il::BlockId block = createBlock(ilFn);
    emitInst(ilFn, jumpTo(block));
    setCurrentBlock(block);
}

bool Lowerer::lowerFinallyBody(const ast::TryStmt& stmt, il::Function& ilFn) {
    enterScope(stmt.finallyBody, ilFn);
    std::vector<const ast::Stmt*> stmts;
    for (const auto& s : stmt.finallyBody) stmts.push_back(s.get());
    const bool ok = lowerStmtList(stmts, ilFn);
    exitScope();
    return ok;
}

// What the number in a completion record says; the ways out that cross the
// `finally` follow, in the order they were met.
namespace {
constexpr int32_t kNormal = 0, kThrow = 1, kLeaving = 2;
}

void Lowerer::enterFinally(il::BlockId block, int32_t completion, std::optional<Value> value, il::Function& ilFn) {
    const il::ValueId held = value && value->type != il::Type::Void ? boxValueIfNeeded(*value, ilFn).id
                                                                    : emitConstUndefined(ilFn);
    const il::ValueId how = ilFn.valueCount++;
    il::Instruction c;
    c.op = il::Op::ConstI32;
    c.type = il::Type::I32;
    c.result = how;
    c.immI32 = completion;
    emitInst(ilFn, c);
    il::Instruction jump = jumpTo(block);
    jump.target.args = {how, held};
    emitInst(ilFn, jump);
}

// Runs the cleanups above `downTo` on the way out `leaving` names, innermost
// first. The first `finally` ends the current block: the end of its body goes on
// with the rest of the way, `value` in hand.
bool Lowerer::runCleanups(size_t downTo, const Leaving& leaving, std::optional<Value> value, il::Function& ilFn) {
    for (size_t i = cleanupStack_.size(); i-- > downTo;) {
        if (currentBlockIsTerminated(ilFn)) break;
        if (cleanupStack_[i].kind == CleanupKind::Finally) {
            auto& ways = cleanupStack_[i].leavings;
            const auto at = std::find_if(ways.begin(), ways.end(), [&](const Leaving& w) { return w.sameAs(leaving); });
            const auto way = static_cast<int32_t>(at - ways.begin());
            if (at == ways.end()) ways.push_back(leaving);
            enterFinally(cleanupStack_[i].finallyBlock, kLeaving + way, value, ilFn);
            break;
        }
        const CleanupFrame frame = cleanupStack_[i];
        if (frame.kind == CleanupKind::IteratorClose || frame.kind == CleanupKind::AsyncIteratorClose) {
            // No block of its own and no handler dance: closing an iterator
            // is one call, and an error its `return` method raises on THIS
            // path (a `break` or a `return`, not a throw) propagates like any
            // other — 7.4.9 discards one only when a throw is already in
            // flight, which is the handler's copy, not this one.
            emitIterClose(frame.iterRecord, /*suppress=*/false, ilFn,
                          frame.kind == CleanupKind::AsyncIteratorClose, frame.noRecordIf);
            continue;
        }
        if (frame.kind == CleanupKind::DisposeSync || frame.kind == CleanupKind::DisposeAsync) {
            const il::BlockId savedHandler = currentHandler_;
            openBlockUnderHandler(frame.outerHandler, ilFn);
            emitDisposeExit(frame.iterRecord, frame.kind == CleanupKind::DisposeAsync,
                            emitConstUndefined(ilFn), /*hasErr=*/false, ilFn);
            currentHandler_ = savedHandler;
            continue;
        }
    }
    return true;
}

bool Lowerer::lowerTryStmt(const ast::TryStmt* tryStmt, il::Function& ilFn) {
    if (!tryStmt->hasFinally) return lowerTryCatch(tryStmt, ilFn);

    // 14.15.3 defines the three-part form as the two-part one wrapped in a
    // finally: the finally covers the catch clause too, so a `throw` from
    // inside `catch` still runs it.
    const il::BlockId bHandler = createBlock(ilFn);
    const il::BlockId bJoin = createBlock(ilFn);
    const il::BlockId bFinally = createBlock(ilFn);
    // All were created BEFORE currentHandler_ moves, so an exception thrown
    // by the finally body itself propagates outward rather than back into
    // this handler.
    const il::BlockId outerHandler = currentHandler_;
    const Value how{ilFn.valueCount++, il::Type::I32};
    const Value held{ilFn.valueCount++, il::Type::Dynamic};
    ilFn.blocks[bFinally].params = {{how.id, how.type}, {held.id, held.type}};

    const auto stateBefore = snapshotVarStates();

    currentHandler_ = bHandler;
    const il::BlockId bProtected = createBlock(ilFn);
    emitInst(ilFn, jumpTo(bProtected));
    setCurrentBlock(bProtected);

    CleanupFrame frame;
    frame.finallyBlock = bFinally;
    frame.jumpDepth = jumpStack_.size();
    frame.outerHandler = outerHandler;
    cleanupStack_.push_back(std::move(frame));
    const bool protectedOk =
        tryStmt->hasCatch ? lowerTryCatch(tryStmt, ilFn) : lowerTryBlock(tryStmt, ilFn);
    const std::vector<Leaving> ways = std::move(cleanupStack_.back().leavings);
    cleanupStack_.pop_back();
    currentHandler_ = outerHandler;
    if (!protectedOk) return false;
    if (!currentBlockIsTerminated(ilFn)) enterFinally(bFinally, kNormal, std::nullopt, ilFn);

    restoreVarStates(stateBefore);
    setCurrentBlock(bHandler);
    const Value pending{ilFn.valueCount++, il::Type::Dynamic};
    il::Instruction take;
    take.op = il::Op::ExcTake;
    take.type = il::Type::Dynamic;
    take.result = pending.id;
    emitInst(ilFn, take);
    enterFinally(bFinally, kThrow, pending, ilFn);

    setCurrentBlock(bFinally);
    if (!lowerFinallyBody(*tryStmt, ilFn)) return false;
    if (!currentBlockIsTerminated(ilFn)) {
        const auto stateAfter = snapshotVarStates();
        const auto goOnIf = [&](int32_t completion, il::BlockId there) {
            const il::BlockId other = createBlock(ilFn);
            emitInst(ilFn, branchOn(emitModeIs(how, static_cast<uint32_t>(completion), ilFn), there, other));
            return other;
        };
        il::BlockId rest = goOnIf(kNormal, bJoin);
        for (size_t k = 0; k < ways.size(); ++k) {
            setCurrentBlock(rest);
            const il::BlockId there = createBlock(ilFn);
            rest = goOnIf(kLeaving + static_cast<int32_t>(k), there);
            setCurrentBlock(there);
            restoreVarStates(stateAfter);
            const bool ok = ways[k].isJump() ? emitJumpCrossingFinallys(ways[k].target, ways[k].toExit, ilFn)
                                             : leaveFunction(ways[k], held, ilFn);
            if (!ok) return false;
        }
        setCurrentBlock(rest);
        il::Instruction rethrow;
        rethrow.op = il::Op::Throw;
        rethrow.type = il::Type::Void;
        rethrow.result = il::kNoValue;
        rethrow.operands = {held.id};
        emitInst(ilFn, rethrow);
    }

    restoreVarStates(stateBefore);
    setCurrentBlock(bJoin);
    return true;
}

bool Lowerer::lowerTryBlock(const ast::TryStmt* tryStmt, il::Function& ilFn) {
    enterScope(tryStmt->body, ilFn);
    std::vector<const ast::Stmt*> stmts;
    for (const auto& s : tryStmt->body) stmts.push_back(s.get());
    const bool ok = lowerStmtList(stmts, ilFn);
    exitScope();
    return ok;
}

bool Lowerer::lowerTryCatch(const ast::TryStmt* tryStmt, il::Function& ilFn) {
    const il::BlockId bHandler = createBlock(ilFn);
    const il::BlockId bJoin = createBlock(ilFn);
    const il::BlockId outerHandler = currentHandler_;

    const auto stateBefore = snapshotVarStates();

    currentHandler_ = bHandler;
    const il::BlockId bProtected = createBlock(ilFn);
    emitInst(ilFn, jumpTo(bProtected));
    setCurrentBlock(bProtected);
    const bool bodyOk = lowerTryBlock(tryStmt, ilFn);
    currentHandler_ = outerHandler;
    if (!bodyOk) return false;

    const auto stateAfterBody = snapshotVarStates();
    if (!currentBlockIsTerminated(ilFn)) emitInst(ilFn, jumpTo(bJoin));

    restoreVarStates(stateBefore);
    setCurrentBlock(bHandler);

    il::ValueId caught = ilFn.valueCount++;
    il::Instruction take;
    take.op = il::Op::ExcTake;
    take.type = il::Type::Dynamic;
    take.result = caught;
    emitInst(ilFn, take);

    // 14.15.2 gives the catch parameter its own declarative environment
    // around the block, so the parameter's names belong to the scope the body
    // is lowered in — the same shape a for-of head's binding has, and the
    // reason `enterScope` takes extra declarations at all.
    std::vector<std::string> bound;
    if (tryStmt->hasCatchParam) {
        if (tryStmt->catchPattern) {
            bound = ast::patternBoundNames(*tryStmt->catchPattern);
        } else {
            bound.push_back(tryStmt->catchName);
        }
    }
    // A pattern may hold code of its own, which sees the parameter's names and
    // not the block's (14.15.2 steps 2 to 8).
    const bool ownScope = tryStmt->catchPattern != nullptr;
    if (ownScope) {
        enterScope({}, ilFn, bound);
    } else {
        enterScope(tryStmt->catchBody, ilFn, bound);
    }

    bool bindOk = true;
    if (tryStmt->hasCatchParam) {
        Value thrown{caught, il::Type::Dynamic};
        if (tryStmt->catchPattern) {
            // A CatchParameter is a BindingPattern like any other, so
            // destructuring applies unchanged — including a default and a rest
            // element inside it.
            PatternTarget target{.declare = true, .isConst = false, .isLet = true, .isVar = false};
            bindOk = lowerPattern(*tryStmt->catchPattern, thrown, target, ilFn);
        } else {
            bindOk = declareVariable(tryStmt->catchName, il::Type::Dynamic, /*isConst=*/false,
                                     /*isLet=*/true, /*isVar=*/false, /*isInitialized=*/true,
                                     caught, tryStmt->span);
            if (bindOk) {
                VarBinding& b = varBindings_[activeVarMap_[tryStmt->catchName]];
                if (b.inEnv) emitEnvSet(envDepthOf(b.envScopeIndex), b.envSlot, thrown, ilFn);
            }
        }
    }

    bool catchOk = bindOk;
    if (catchOk) {
        if (ownScope) enterScope(tryStmt->catchBody, ilFn);
        std::vector<const ast::Stmt*> catchStmts;
        for (const auto& s : tryStmt->catchBody) catchStmts.push_back(s.get());
        catchOk = lowerStmtList(catchStmts, ilFn);
        if (ownScope) exitScope();
    }
    exitScope();
    if (!catchOk) return false;

    if (!currentBlockIsTerminated(ilFn)) emitInst(ilFn, jumpTo(bJoin));

    // A catch clause that always leaves makes the join the end of the body, and
    // what the body assigned may be in SSA (ast/assigned.h getTryAssignedNames).
    // Asked of the syntax, as that is: a `throw` leaves an open, dead block here.
    restoreVarStates(ast::catchAlwaysLeaves(*tryStmt) ? stateAfterBody : stateBefore);
    setCurrentBlock(bJoin);
    return true;
}

}  // namespace bronze::lower
