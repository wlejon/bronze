// Statement lowering: the hoisting statement-list pass, the statement
// dispatcher, and the statements that are not control flow. Control-flow
// statements live in lower_control.cpp.

#include <string>
#include <vector>

#include "lower/lowerer.h"
#include "lower/native_manifest.h"

namespace bronze::lower {

bool Lowerer::lowerStmtList(const std::vector<const ast::Stmt*>& stmts, il::Function& ilFn) {
    // Function declarations hoist: every one in this list is bound before any
    // statement runs, so code above a declaration can call it. A nested
    // declaration IS a closure — there is no second code path for it.
    for (const auto* stmt : stmts) {
        const auto* fnDecl = dynamic_cast<const ast::FunctionDecl*>(stmt);
        if (!fnDecl) continue;
        auto closure = lowerClosure(*fnDecl, fnDecl->name, fnDecl->name, fnDecl->params,
                                    fnDecl->returnType, fnDecl->body, fnDecl->span, ilFn);
        if (!closure) return false;
        if (!declareVariable(fnDecl->name, il::Type::Dynamic, /*isConst=*/false,
                             /*isLet=*/true, /*isVar=*/false, /*isInitialized=*/true,
                             closure->id, fnDecl->span)) {
            return false;
        }
        VarBinding& b = varBindings_[activeVarMap_[fnDecl->name]];
        if (b.inEnv) {
            emitEnvSet(envDepthOf(b.envScopeIndex), b.envSlot, *closure, ilFn);
            // The other half of the static call plan (lower_scope.cpp): the
            // scope plan already decided this slot can hold nothing else, and
            // this is where the IL function it holds becomes known. Every call
            // of the name lowered AFTER this point may be a direct one.
            recordStableFunctionSlot(b.envScopeIndex, b.envSlot, lastClosureFnIndex_);
        }
    }
    bool hasUsing = false;
    bool anyAsyncUsing = false;
    for (const auto* stmt : stmts) {
        if (const auto* vd = dynamic_cast<const ast::VarDecl*>(stmt);
            vd && (vd->isUsing || vd->isAwaitUsing)) {
            hasUsing = true;
            if (vd->isAwaitUsing) anyAsyncUsing = true;
        }
    }
    if (hasUsing) {
        return lowerStmtListWithDispose(stmts, anyAsyncUsing, ilFn);
    }
    for (const auto* stmt : stmts) {
        if (dynamic_cast<const ast::FunctionDecl*>(stmt)) continue;
        // Statements after this list's `return`, `break` or `continue` are
        // unreachable, and there is no block left to put them in: emitting
        // them would append instructions after a terminator, which the
        // verifier rejects — `function f() { return 3; g(); }` failed to
        // compile at all, reporting the verifier's internal wording.
        //
        // Dropping them is the language's answer rather than a convenience:
        // unreachable code has no effect. What a dead region CAN still
        // contribute is hoisting, and the pass above has already done it, so
        // a function declared below a `return` is bound either way.
        if (currentBlockIsTerminated(ilFn)) break;
        if (!lowerStmt(*stmt, ilFn)) return false;
    }
    return true;
}

bool Lowerer::lowerStmt(const ast::Stmt& stmt, il::Function& ilFn) {
    // A classic script's marker: the top-level code after it is in that
    // script's mode.
    if (!scriptStrictAt_.empty()) {
        if (auto it = scriptStrictAt_.find(&stmt); it != scriptStrictAt_.end()) strictCode_ = it->second;
    }
    if (const auto* blockStmt = dynamic_cast<const ast::BlockStmt*>(&stmt)) {
        enterScope(blockStmt->stmts, ilFn);
        std::vector<const ast::Stmt*> stmts;
        for (const auto& s : blockStmt->stmts) stmts.push_back(s.get());
        if (!lowerStmtList(stmts, ilFn)) return false;
        exitScope();
        return true;
    }

    // This statement's span is what its unpositioned instructions carry
    // (emitInst, `currentStmtSpan_`); a nested statement narrows it and hands
    // it back on its way out, whichever return below it leaves through.
    struct StmtSpanScope {
        Span& slot;
        Span outer;
        ~StmtSpanScope() { slot = outer; }
    } stmtSpanScope{currentStmtSpan_, currentStmtSpan_};
    currentStmtSpan_ = stmt.span;

    if (const auto* varDecl = dynamic_cast<const ast::VarDecl*>(&stmt)) {
        return lowerVarDecl(varDecl, ilFn);
    }

    if (const auto* classDecl = dynamic_cast<const ast::ClassDecl*>(&stmt)) {
        return lowerClassDecl(classDecl, ilFn);
    }

    if (const auto* retStmt = dynamic_cast<const ast::ReturnStmt*>(&stmt)) {
        return lowerReturnStmt(retStmt, ilFn);
    }

    if (const auto* exprStmt = dynamic_cast<const ast::ExprStmt*>(&stmt)) {
        auto val = lowerExpr(*exprStmt->expr, ilFn);
        if (!val) return false;
        return true;
    }

    if (const auto* ifStmt = dynamic_cast<const ast::IfStmt*>(&stmt)) {
        return lowerIfStmt(ifStmt, ilFn);
    }

    if (const auto* whileStmt = dynamic_cast<const ast::WhileStmt*>(&stmt)) {
        return lowerWhileStmt(whileStmt, ilFn);
    }

    if (const auto* doWhileStmt = dynamic_cast<const ast::DoWhileStmt*>(&stmt)) {
        return lowerDoWhileStmt(doWhileStmt, ilFn);
    }

    if (const auto* forStmt = dynamic_cast<const ast::ForStmt*>(&stmt)) {
        return lowerForStmt(forStmt, ilFn);
    }

    if (const auto* breakStmt = dynamic_cast<const ast::BreakStmt*>(&stmt)) {
        return lowerBreakStmt(breakStmt, ilFn);
    }

    if (const auto* continueStmt = dynamic_cast<const ast::ContinueStmt*>(&stmt)) {
        return lowerContinueStmt(continueStmt, ilFn);
    }

    if (dynamic_cast<const ast::DebuggerStmt*>(&stmt)) {
        return true;
    }

    if (const auto* sw = dynamic_cast<const ast::SwitchStmt*>(&stmt)) {
        return lowerSwitchStmt(sw, ilFn);
    }

    if (const auto* labeled = dynamic_cast<const ast::LabeledStmt*>(&stmt)) {
        return lowerLabeledStmt(labeled, ilFn);
    }

    if (const auto* fi = dynamic_cast<const ast::ForInStmt*>(&stmt)) {
        return lowerForInStmt(fi, ilFn);
    }

    if (const auto* fo = dynamic_cast<const ast::ForOfStmt*>(&stmt)) {
        return lowerForOfStmt(fo, ilFn);
    }

    if (const auto* tr = dynamic_cast<const ast::TryStmt*>(&stmt)) {
        return lowerTryStmt(tr, ilFn);
    }

    if (const auto* th = dynamic_cast<const ast::ThrowStmt*>(&stmt)) {
        return lowerThrowStmt(th, ilFn);
    }

    if (dynamic_cast<const ast::ExportNamesDecl*>(&stmt)) {
        // `export { a as b };` names bindings and evaluates nothing — all of
        // its effect is in the declaration beside it, which is lowered as an
        // ordinary declaration. The linker removes these before lowering runs
        // on a real build; a test that lowers one parsed file still meets one.
        return true;
    }
    if (dynamic_cast<const ast::ImportDecl*>(&stmt)) {
        // Not the same: an import BINDS a name, and if one reaches lowering
        // then the binding was never resolved to the module that defines it.
        // That is a broken pipeline, not a construct with no effect.
        diags_.error(stmt.span,
                     "internal error: an import declaration reached lowering; the module linker "
                     "did not run");
        return false;
    }

    diags_.error(stmt.span, "unsupported AST node");
    return false;
}

bool Lowerer::lowerVarDecl(const ast::VarDecl* varDecl, il::Function& ilFn) {
    il::ValueId initId = il::kNoValue;
    il::Type declType = il::Type::Dynamic;

    // A destructuring declaration binds several names from one value, so none
    // of the single-name machinery below applies: no annotation (there is no
    // one name to annotate), no proven-number unboxing (the pieces come out of
    // a dynamic read), and an initialiser the parser has already made
    // mandatory.
    if (varDecl->pattern) {
        auto initVal = lowerExpr(*varDecl->init, ilFn);
        if (!initVal) return false;
        PatternTarget target{.declare = true,
                             .isConst = varDecl->isConst,
                             .isLet = !varDecl->isConst && !varDecl->isVar,
                             .isVar = varDecl->isVar};
        return lowerPattern(*varDecl->pattern, boxValueIfNeeded(*initVal, ilFn), target, ilFn);
    }

    // 14.3.2.1: `var x;` with no initializer evaluates to nothing. The
    // binding was made when the function (or script) was entered, and a
    // write that ran before this statement (`if (!(m = re.exec(s))) throw…;
    // var m;`, d3) keeps its value.
    if (varDecl->isVar && !varDecl->init && activeVarMap_.contains(varDecl->name)) return true;

    std::string initNativeClass;
    if (varDecl->init) {
        // 14.3.1.2 / 14.3.2.1: an anonymous function on the right of a
        // binding takes the binding's name, which is what makes
        // `const f = () => {}` report `f.name === "f"`.
        const std::optional<Value> initVal =
            lowerNamedEvaluation(*varDecl->init, sourceSpelling(varDecl->name), ilFn);
        if (!initVal) return false;
        declType = initVal->type;

        // What the initialiser is known to be a handle of, noted against the
        // binding once it exists (below): a `new` of a native class, a native
        // returning one, or a copy of a binding already known.
        initNativeClass = initVal->nativeClass;

        initId = initVal->id;
        if (varDecl->isUsing || varDecl->isAwaitUsing) {
            // ES2026: AddDisposableResource runs AFTER evaluating RHS and BEFORE
            // initializing the lexical binding (strict TDZ order).
            emitDisposeAdd(disposeScopeStack_.back(), boxValueIfNeeded(*initVal, ilFn),
                           varDecl->isAwaitUsing, ilFn);
        }
    }

    bool isInitialized = varDecl->init != nullptr;
    if (!varDecl->init) {
        if (!varDecl->isConst && declType == il::Type::Dynamic) {
            // JS: `let x;` / `var x;` binds undefined right here — the TDZ
            // ends at the declaration, not at the first assignment. Which is
            // why `declType` is `Dynamic` for every uninitialised
            // declaration: a typed slot has no room for `undefined`.
            il::ValueId undefId = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::ConstUndefined;
            inst.type = il::Type::Dynamic;
            inst.result = undefId;
            emitInst(ilFn, inst);
            initId = undefId;
            isInitialized = true;
        }
    }

    bool isConst = varDecl->isConst;
    bool isVar = varDecl->isVar;
    bool isLet = !isConst && !isVar;

    if (!declareVariable(varDecl->name, declType, isConst, isLet, isVar, isInitialized,
                         initId, varDecl->span)) {
        return false;
    }
    // A captured declaration's initial value has to reach its
    // environment slot; the SSA value alone is invisible to any
    // closure over it.
    VarBinding& bound = varBindings_[activeVarMap_[varDecl->name]];
    if (bound.inEnv && isInitialized && initId != il::kNoValue) {
        emitEnvSet(envDepthOf(bound.envScopeIndex), bound.envSlot,
                   Value{initId, declType}, ilFn);
    }
    noteNativeClassOfBinding(varDecl->name, initNativeClass);
    return true;
}

bool Lowerer::lowerReturnStmt(const ast::ReturnStmt* retStmt, il::Function& ilFn) {
    // In a coroutine body `return` completes the body, and the runtime makes
    // its value the final `{ value, done: true }` or the promise's result.
    if (coro_) return lowerCoroutineReturn(retStmt, ilFn);
    if (retStmt->value) {
        auto val = lowerExpr(*retStmt->value, ilFn);
        if (!val) return false;

        if (ilFn.returnType == il::Type::Void) {
            ilFn.returnType = val->type;
        } else if (ilFn.returnType == il::Type::Dynamic) {
            val = boxValueIfNeeded(*val, ilFn);
        } else if (val->type == il::Type::Dynamic) {
            val = unboxValueIfNeeded(*val, ilFn.returnType, ilFn);
        }

        // 14.15.3: the try's completion is [return, V] and the finally runs
        // AFTER V is computed — so the expression is lowered above, then every
        // enclosing `finally` runs, then the value leaves. A `return` inside
        // one of them terminates the block first and wins, which is the whole
        // of "a completion from inside finally overrides the pending one".
        if (!runCleanups(0, ilFn)) return false;
        if (currentBlockIsTerminated(ilFn)) return true;

        // 10.2.2 step 10: a derived constructor returns the object it names,
        // its receiver for `undefined`, and raises a TypeError for anything
        // else.
        if (derivedCtorThis_ && val->type == il::Type::Dynamic) {
            return emitDerivedCtorReturn(*val, retStmt, ilFn);
        }

        il::Instruction inst;
        inst.op = il::Op::Ret;
        inst.type = val->type;
        inst.result = il::kNoValue;
        inst.operands = {val->id};
        emitInst(ilFn, inst);
    } else {
        if (!runCleanups(0, ilFn)) return false;
        if (currentBlockIsTerminated(ilFn)) return true;
        il::Instruction inst;
        inst.op = il::Op::Ret;
        inst.type = il::Type::Void;
        inst.result = il::kNoValue;
        // A derived constructor's `return;` returns its receiver (10.2.2
        // step 10, the undefined case), which `super()` may have rebound.
        if (derivedCtorThis_ && ilFn.returnType == il::Type::Dynamic) {
            if (!emitThisBindingCheck(retStmt, retStmt->span, ilFn)) return false;
            const Value self = boxValueIfNeeded(
                readBinding(varBindings_[activeVarMap_.at("this")], ilFn), ilFn);
            inst.type = self.type;
            inst.operands = {self.id};
            emitInst(ilFn, inst);
            return true;
        }
        // 14.10.1: `return;` returns UNDEFINED, which is a value — so in a
        // function whose calling convention says it returns one, this is not
        // a void return. Emitting one anyway produced a `ret void` in a
        // function typed to return an i64, which LLVM's verifier rejected
        // and nothing before it did: the early-exit-then-value-return shape
        // (`if (x === undefined) return; ... return v;`) is ordinary, and it
        // failed to compile at all. Falling off the END of the same function
        // already produced the undefined here (see lowerFunctionBody); this
        // is the same rule reached by the other door.
        if (ilFn.returnType != il::Type::Void) {
            il::ValueId undefVal = ilFn.valueCount++;
            il::Instruction constInst;
            constInst.op = il::Op::ConstUndefined;
            constInst.type = il::Type::Dynamic;
            constInst.result = undefVal;
            emitInst(ilFn, constInst);
            Value ret = coerceToType(Value{undefVal, il::Type::Dynamic}, ilFn.returnType, ilFn);
            inst.type = ret.type;
            inst.operands = {ret.id};
        }
        emitInst(ilFn, inst);
    }
    return true;
}

}  // namespace bronze::lower
