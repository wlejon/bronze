// ES2026 Explicit Resource Management (`using` and `await using`) lowering.
//
// Each statement list (or `for (using ...)` loop) that directly contains one
// or more `using` / `await using` declarations opens a lexical disposal scope
// (`dispose.open`), registers each initialized resource (`dispose.add`) before
// binding initialization, and disposes resources in LIFO order on normal exit,
// `return`/`break`/`continue` (via `cleanupStack_`), and thrown exceptions (via
// an enclosing handler block that threads `SuppressedError` chaining).

#include <string>
#include <vector>

#include "lower/lowerer.h"
#include "ast/ast.h"

namespace bronze::lower {

namespace {

il::Instruction makeJump(il::BlockId target) {
    il::Instruction inst;
    inst.op = il::Op::Jump;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.target = il::BlockTarget{.block = target, .args = {}};
    return inst;
}

}  // namespace

il::ValueId Lowerer::emitDisposeOpen(il::Function& ilFn) {
    il::ValueId scope = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::DisposeOpen;
    inst.type = il::Type::Dynamic;
    inst.result = scope;
    emitInst(ilFn, inst);
    return scope;
}

void Lowerer::emitDisposeAdd(il::ValueId scope, Value val, bool isAsync, il::Function& ilFn) {
    il::Instruction inst;
    inst.op = il::Op::DisposeAdd;
    inst.type = il::Type::Void;
    inst.result = il::kNoValue;
    inst.operands = {scope, val.id};
    inst.immI32 = isAsync ? 1 : 0;
    emitInst(ilFn, inst);
}

void Lowerer::emitDisposeExit(il::ValueId scope, bool isAsync, il::ValueId errVal, bool hasErr,
                              il::Function& ilFn) {
    if (!isAsync) {
        il::Instruction inst;
        inst.op = il::Op::DisposeSync;
        inst.type = il::Type::Void;
        inst.result = il::kNoValue;
        inst.operands = {scope, errVal};
        inst.immI32 = hasErr ? 1 : 0;
        emitInst(ilFn, inst);
        return;
    }

    il::ValueId promiseRes = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::DisposeAsync;
    inst.type = il::Type::Dynamic;
    inst.result = promiseRes;
    inst.operands = {scope, errVal};
    inst.immI32 = hasErr ? 1 : 0;
    emitInst(ilFn, inst);

    il::ValueId isNullish = ilFn.valueCount++;
    il::Instruction nullish;
    nullish.op = il::Op::IsNullish;
    nullish.type = il::Type::Bool;
    nullish.result = isNullish;
    nullish.operands = {promiseRes};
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
    (void)lowerAwaitValue(Value{promiseRes, il::Type::Dynamic}, Span{}, ilFn);
    emitInst(ilFn, makeJump(bDone));

    setCurrentBlock(bDone);
}

bool Lowerer::lowerStmtListWithDispose(const std::vector<const ast::Stmt*>& stmts, bool isAsync,
                                       il::Function& ilFn) {
    const il::ValueId scope = emitDisposeOpen(ilFn);
    const il::BlockId outerHandler = currentHandler_;
    const il::BlockId bHandler = createBlock(ilFn);
    const il::BlockId bJoin = createBlock(ilFn);
    const auto stateBefore = snapshotVarStates();

    currentHandler_ = bHandler;
    const il::BlockId bProtected = createBlock(ilFn);
    emitInst(ilFn, makeJump(bProtected));
    setCurrentBlock(bProtected);

    disposeScopeStack_.push_back(scope);
    cleanupStack_.push_back(CleanupFrame{isAsync ? CleanupKind::DisposeAsync : CleanupKind::DisposeSync,
                                         nullptr, scope, jumpStack_.size(), outerHandler});

    bool bodyOk = true;
    for (const auto* stmt : stmts) {
        if (ast::exactAs<const ast::FunctionDecl*>(stmt)) continue;
        if (currentBlockIsTerminated(ilFn)) break;
        if (!lowerStmt(*stmt, ilFn)) {
            bodyOk = false;
            break;
        }
    }

    cleanupStack_.pop_back();
    disposeScopeStack_.pop_back();
    currentHandler_ = outerHandler;
    if (!bodyOk) return false;

    const bool normalTerminated = currentBlockIsTerminated(ilFn);
    const auto stateAfterNormal = snapshotVarStates();
    if (!normalTerminated) {
        openBlockUnderHandler(outerHandler, ilFn);
        emitDisposeExit(scope, isAsync, emitConstUndefined(ilFn), /*hasErr=*/false, ilFn);
        if (!currentBlockIsTerminated(ilFn)) emitInst(ilFn, makeJump(bJoin));
    }

    // Exception path: take the thrown value, run LIFO disposal with `hasErr=1`
    // (which chains SuppressedError and throws/rejects), then emit a Throw
    // terminator so the block never flows into `bJoin`.
    restoreVarStates(stateBefore);
    setCurrentBlock(bHandler);
    il::ValueId pending = ilFn.valueCount++;
    il::Instruction take;
    take.op = il::Op::ExcTake;
    take.type = il::Type::Dynamic;
    take.result = pending;
    emitInst(ilFn, take);
    emitDisposeExit(scope, isAsync, pending, /*hasErr=*/true, ilFn);
    if (!currentBlockIsTerminated(ilFn)) {
        il::Instruction rethrow;
        rethrow.op = il::Op::Throw;
        rethrow.type = il::Type::Void;
        rethrow.result = il::kNoValue;
        rethrow.operands = {pending};
        emitInst(ilFn, rethrow);
    }

    restoreVarStates(normalTerminated ? stateBefore : stateAfterNormal);
    setCurrentBlock(bJoin);
    return true;
}

bool Lowerer::lowerForStmtWithDispose(const ast::ForStmt* forStmt, const std::string& label,
                                      bool isAsync, il::Function& ilFn) {
    const il::ValueId scope = emitDisposeOpen(ilFn);
    const il::BlockId outerHandler = currentHandler_;
    const il::BlockId bHandler = createBlock(ilFn);
    const il::BlockId bJoin = createBlock(ilFn);
    const auto stateBefore = snapshotVarStates();

    currentHandler_ = bHandler;
    const il::BlockId bProtected = createBlock(ilFn);
    emitInst(ilFn, makeJump(bProtected));
    setCurrentBlock(bProtected);

    disposeScopeStack_.push_back(scope);
    cleanupStack_.push_back(CleanupFrame{isAsync ? CleanupKind::DisposeAsync : CleanupKind::DisposeSync,
                                         nullptr, scope, jumpStack_.size(), outerHandler});

    const bool bodyOk = lowerForStmtBody(forStmt, label, ilFn);

    cleanupStack_.pop_back();
    disposeScopeStack_.pop_back();
    currentHandler_ = outerHandler;
    if (!bodyOk) return false;

    const bool normalTerminated = currentBlockIsTerminated(ilFn);
    const auto stateAfterNormal = snapshotVarStates();
    if (!normalTerminated) {
        openBlockUnderHandler(outerHandler, ilFn);
        emitDisposeExit(scope, isAsync, emitConstUndefined(ilFn), /*hasErr=*/false, ilFn);
        if (!currentBlockIsTerminated(ilFn)) emitInst(ilFn, makeJump(bJoin));
    }

    restoreVarStates(stateBefore);
    setCurrentBlock(bHandler);
    il::ValueId pending = ilFn.valueCount++;
    il::Instruction take;
    take.op = il::Op::ExcTake;
    take.type = il::Type::Dynamic;
    take.result = pending;
    emitInst(ilFn, take);
    emitDisposeExit(scope, isAsync, pending, /*hasErr=*/true, ilFn);
    if (!currentBlockIsTerminated(ilFn)) {
        il::Instruction rethrow;
        rethrow.op = il::Op::Throw;
        rethrow.type = il::Type::Void;
        rethrow.result = il::kNoValue;
        rethrow.operands = {pending};
        emitInst(ilFn, rethrow);
    }

    restoreVarStates(normalTerminated ? stateBefore : stateAfterNormal);
    setCurrentBlock(bJoin);
    return true;
}

}  // namespace bronze::lower
