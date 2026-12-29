// The CLOSURE VALUE: the IL function a function expression or a nested function
// declaration becomes, the per-function state saved and restored around its
// body, and the `func.create` that captures the record innermost at the site.

#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "ast/queries.h"
#include "ast/ast.h"
#include "lower/lowerer.h"

namespace bronze::lower {

// Shared by function expressions and nested function declarations: both produce
// a closure value over the environment that is innermost at the creation site.
std::optional<Lowerer::Value> Lowerer::lowerNamedEvaluation(const ast::Expr& expr,
                                                            const std::string& name,
                                                            il::Function& ilFn) {
    // An anonymous class expression is named the same way (15.7.15
    // ClassDefinitionEvaluation takes the NamedEvaluation name); a class that
    // wrote its own name keeps it.
    if (const auto* cls = ast::exactAs<const ast::ClassExpr*>(&expr)) {
        if (!cls->name.empty()) return lowerExpr(expr, ilFn);
        return lowerClassExpr(cls, ilFn, name);
    }
    const auto* fn = ast::exactAs<const ast::FunctionExpr*>(&expr);
    // A function expression that wrote its OWN name keeps it: 15.2.5 binds that
    // name inside the body and 8.6.2 does not apply, so `const f = function g()
    // {}` has `f.name === "g"`.
    if (!fn || !fn->name.empty()) return lowerExpr(expr, ilFn);
    return lowerClosure(*fn, /*declaredName=*/"", name, fn->params, fn->returnType, fn->body,
                        fn->span, ilFn, fn->isArrow);
}

std::optional<Lowerer::Value> Lowerer::lowerClosure(const ast::Node& site,
                                                    const std::string& declaredName,
                                                    const std::optional<std::string>& jsName,
                                                    const std::vector<ast::Param>& params,
                                                    const ast::TypeNodePtr& /*returnTypeAnn*/,
                                                    const std::vector<ast::StmtPtr>& body,
                                                    Span span, il::Function& ilFn, bool isArrow,
                                                    bool bindsOwnName) {
    std::string fnName = declaredName;
    if (fnName.empty()) {
        anonFnCounter_ = std::max(anonFnCounter_, static_cast<uint32_t>(ilModule_.functions.size()));
        fnName = "__anon_fn_" + std::to_string(anonFnCounter_++);
    }
    il::Function newFn;
    newFn.name = fnName;
    // The key constant is allocated here even for the empty name, because "" is
    // a real answer — 10.2.9 gives an anonymous function expression exactly that
    // — and the runtime has to be able to tell it from "no name recorded".
    if (jsName) newFn.nameKeyIndex = getKeyConstantIndex(*jsName);
    newFn.returnType = il::Type::Dynamic;
    const size_t outerEnvDepth = envScopes_.size();
    const auto* siteFnExpr = ast::exactAs<const ast::FunctionExpr*>(&site);
    const auto* siteFnDecl = ast::exactAs<const ast::FunctionDecl*>(&site);
    const bool isGenerator = (siteFnExpr && siteFnExpr->isGenerator) ||
                             (siteFnDecl && siteFnDecl->isGenerator);
    const bool isAsync =
        (siteFnExpr && siteFnExpr->isAsync) || (siteFnDecl && siteFnDecl->isAsync);

    // 15.2.5 InstantiateOrdinaryFunctionExpression, the named branch: a
    // function expression that wrote its own name is created in a declarative
    // environment of its own holding ONE immutable binding of that name, and
    // that record — not the enclosing one — is the closure's scope. So the
    // recursive reference in `(function fact(n) { return n * fact(n - 1) })` is
    // an ordinary capture: the body resolves `fact` through the environment
    // chain like any other free name, one hop further out than its own record.
    //
    // A generator has such a record whatever its body mentions: its stub finds
    // the function there, for the prototype of the object it makes, and the
    // runtime keeps that function's first generator in a second slot
    // (coro.cpp, bronze_generator_adopt).
    //
    // Built otherwise only where the body (or a parameter default, which is code of
    // this function that the body does not contain) actually mentions the name. The
    // binding is unobservable otherwise, and paying a record per evaluation for
    // it would change the IL of every `function f() {}` in the program.
    //
    // The enclosing function's environment is saved HERE, before the record
    // replaces it as the current one: the restore at the end of this function
    // hands it back, and a save taken after the swap handed back the record —
    // so the statement after `(function walk(n) { ... })(root)` read the
    // enclosing function's first slot out of the record and got the closure.
    const il::ValueId outerEnvValue = currentEnvValue_;
    il::ValueId nfeEnv = il::kNoValue;
    {
        std::string slot = isGenerator ? "%generator" : "";
        if (bindsOwnName && !isArrow && !declaredName.empty()) {
            auto referenced = ast::getReferencedNames(body);
            for (auto& name : ast::getParamReferencedNames(params)) {
                referenced.insert(std::move(name));
            }
            if (referenced.contains(declaredName)) slot = declaredName;
        }
        if (!slot.empty()) {
            const uint32_t slots = isGenerator ? 2 : 1;
            nfeEnv = emitEnvCreate(slots, ilFn);
            EnvScopeInfo info;
            info.slotOf[slot] = 0;
            info.slotNames = {slot};
            if (isGenerator) info.slotNames.push_back("%first");
            info.slotIsLexical.assign(slots, false);
            info.slotIsDefiniteInit.assign(slots, false);
            // The whole point of the record: 15.2.5 step 3 is
            // CreateImmutableBinding, so an inner `fact = x` stores nothing.
            info.slotImmutable.assign(slots, SlotImmutability::Silent);
            info.envValue = nfeEnv;
            envScopes_.push_back(std::move(info));
            currentEnvValue_ = nfeEnv;
        }
    }

    // A function only requires an environment parameter when it captures from an
    // enclosing non-module scope, is a generator/async function, has an NFE
    // binding, or is an arrow reading outer `this`/`arguments`. Top-level methods
    // and closures without outer lexical scopes have `needsEnv == false`, allowing
    // direct calls and IC latching.
    const size_t nonModuleScopeThreshold =
        (moduleEnvScope_ != std::numeric_limits<size_t>::max()) ? 1 : 0;
    const bool envFreeKind =
        !isGenerator && !isAsync && !pendingDerivedCtor_ && nfeEnv == il::kNoValue &&
        (!isArrow || (!ast::usesThis(params, body) && !ast::usesArguments(params, body) &&
                      !ast::usesNewTarget(params, body)));
    // Non-module enclosing scopes whose slots are never referenced by this
    // body/params (and with no direct eval or private scopes) need not keep
    // env-free methods/getters behind `needsEnv = true` inside IIFE wrappers.
    std::vector<EnvScopeInfo> skippedOuterScopes;
    if (envFreeKind && envScopes_.size() > nonModuleScopeThreshold && privateScopes_.empty()) {
        auto referenced = ast::getReferencedNames(body);
        for (auto& name : ast::getParamReferencedNames(params)) referenced.insert(std::move(name));
        if (!referenced.contains("eval")) {
            bool anySlotReferenced = false;
            for (size_t i = nonModuleScopeThreshold; i < envScopes_.size() && !anySlotReferenced; ++i) {
                const auto& scope = envScopes_[i];
                if (referenced.size() < scope.slotOf.size()) {
                    for (const std::string& name : referenced) {
                        if (scope.slotOf.contains(name)) {
                            anySlotReferenced = true;
                            break;
                        }
                    }
                } else {
                    for (const std::string& slot : scope.slotNames) {
                        if (referenced.contains(slot)) {
                            anySlotReferenced = true;
                            break;
                        }
                    }
                }
            }
            if (!anySlotReferenced) {
                skippedOuterScopes.reserve(envScopes_.size() - nonModuleScopeThreshold);
                for (size_t i = nonModuleScopeThreshold; i < envScopes_.size(); ++i) {
                    skippedOuterScopes.push_back(std::move(envScopes_[i]));
                }
                envScopes_.resize(nonModuleScopeThreshold);
            }
        }
    } else if (envFreeKind && !envScopes_.empty() && envScopes_.back().homeOnly &&
               outerEnvDepth - 1 <= nonModuleScopeThreshold) {
        auto referenced = ast::getReferencedNames(body);
        for (auto& name : ast::getParamReferencedNames(params)) referenced.insert(std::move(name));
        const std::vector<std::string>& home = envScopes_.back().slotNames;  // its two slots
        if (!referenced.contains(home[0]) && !referenced.contains(home[1])) {
            skippedOuterScopes.push_back(std::move(envScopes_.back()));
            envScopes_.pop_back();
        }
    }
    const bool needsEnv = !(envFreeKind && envScopes_.size() <= nonModuleScopeThreshold);

    newFn.needsEnv = needsEnv;
    if (needsEnv) {
        newFn.params.push_back({"__env", il::Type::Dynamic});
    }
    // An arrow deliberately does NOT take a receiver parameter, however it is
    // called: its `this` is the enclosing function's, read from the
    // environment. Giving it one would be a second, contradictory answer to the
    // same question.
    //
    // A derived constructor always takes one, even one whose body never
    // names it: what it returns when it falls off its end or writes a bare
    // `return` is its receiver binding, which has to be tested for having
    // been bound (lower_derived_ctor.cpp) — `constructor() {}` with no
    // `super()` is a ReferenceError at the end of the body.
    if (!isArrow && (pendingDerivedCtor_ || ast::usesThis(params, body))) {
        newFn.needsThis = true;
        newFn.params.push_back({"__this", il::Type::Dynamic});
    }
    // An arrow has no `arguments` either, and for the same reason: it sees the
    // enclosing function's through the environment.
    if (!isArrow && ast::usesArguments(params, body)) {
        newFn.needsArguments = true;
        newFn.argumentsIsList = ast::readsArgumentsAsList(params, body);
        newFn.argumentsIsCount = newFn.argumentsIsList && !isGenerator && !isAsync &&
                                 ast::readsArgumentsInBodyOnly(params, body);
        newFn.params.push_back({"__arguments", il::Type::Dynamic});
    }
    // A closure's parameters and return are always the uniform dynamic
    // convention, and an annotation cannot change that.
    for (const auto& param : params) {
        newFn.params.push_back(
            {param.pattern ? "__pattern" + std::to_string(newFn.params.size()) : param.name,
             il::Type::Dynamic});
    }
    applyParamShape(params, newFn);
    addForwardedParams(params, body, newFn);
    newFn.valueCount = static_cast<uint32_t>(newFn.params.size());
    // `span` is the SITE's, and for a class that is the whole `class C {...}`
    // rather than the constructor's own text — which is exactly what
    // `Class.toString()` has to return, so no caller special-cases it.
    newFn.sourceFile = span.file;
    newFn.sourceBegin = span.begin;
    newFn.sourceEnd = span.end;
    std::string dName = jsName.has_value() && !jsName->empty() ? *jsName : fnName;
    if (dName.empty() || dName.rfind("__anon_fn", 0) == 0) {
        dName = "<anonymous>";
    }
    newFn.displayName = dName;
    if (isAsync) newFn.descFlags |= BRONZE_FN_DESC_ASYNC;

    // The enclosing function's state, set aside for the nested body and put
    // back after it. What the body starts from empty (lowerBodyWithPlan
    // clears it, enterFunctionEnv recomputes it, and nothing between here
    // and there reads it) moves out rather than being copied: at the top
    // level of a large module these hold thousands of names, once per
    // closure.
    size_t outerBlockIdx = currentBlockIdx_;
    auto outerVarBindings = std::move(varBindings_);
    const size_t outerArgumentsBinding = argumentsBinding_;
    varBindings_.clear();
    auto outerVarNativeClasses = std::move(varNativeClasses_);
    varNativeClasses_.clear();
    auto outerActiveVarMap = std::move(activeVarMap_);
    activeVarMap_.clear();
    // The `func.ref` memo is per IL FUNCTION: a `Value` in it names an
    // instruction result, and result ids are numbered within one function.
    // `lowerFunctionBody` clears it on the way in, which is only half of what
    // an entry/exit pair needs — without the restore, the enclosing function
    // came back holding the CALLEE's ids, so a later mention of a top-level
    // `function` in the caller read whatever instruction happened to have that
    // number. `(function () { h(g, 4); })(); h(g, 3);` called the anonymous
    // function twice and never called `h` again. Saved with the rest of the
    // per-function state, and restored below with it.
    auto outerFunctionRefMap = std::move(functionRefMap_);
    functionRefMap_.clear();
    auto outerScopeDepth = currentScopeDepth_;
    auto outerVarDeclCounter = varDeclCounter_;
    auto outerJumpStack = std::move(jumpStack_);
    jumpStack_.clear();
    // Labels do not cross a function boundary: `break outer` inside a nested
    // function names nothing, and the outer label must not be visible to it.
    auto outerLabelStack = labelStack_;
    labelStack_.clear();
    auto outerScopeHasEnv = std::move(scopeHasEnv_);
    scopeHasEnv_.clear();
    auto outerCaptured = std::move(capturedNames_);
    capturedNames_.clear();
    auto outerMemoryNames = std::move(memoryNames_);
    memoryNames_.clear();
    // A `return` inside a nested function runs THAT function's finallys and
    // none of the enclosing ones, exactly as `break outer` names nothing
    // across the same boundary.
    auto outerCleanupStack = cleanupStack_;
    cleanupStack_.clear();
    auto outerDisposeStack = disposeScopeStack_;
    disposeScopeStack_.clear();
    auto outerHandler = currentHandler_;
    currentHandler_ = il::kNoBlock;
    auto outerEntryEnvValue = entryEnvValue_;
    auto outerImmutableEnvCache = std::move(immutableEnvCache_);
    auto outerThisValue = currentThisValue_;
    auto outerIsArrow = currentFunctionIsArrow_;
    currentFunctionIsArrow_ = isArrow;
    // The prologue decides this for the body it opens; an arrow inside a
    // derived constructor reaches the receiver through the record instead.
    const bool outerDerivedCtorThis = derivedCtorThis_;
    // Strictness comes from the FUNCTION NODE, not from the enclosing code:
    // the parser has already resolved inheritance (a function inside strict
    // code is strict) and a body's own `"use strict"` (a strict function
    // inside sloppy code). `site` is that node, which is why nothing here has
    // to be passed a flag.
    const bool outerStrict = strictCode_;
    if (siteFnExpr) {
        strictCode_ = siteFnExpr->strict;
    } else if (siteFnDecl) {
        strictCode_ = siteFnDecl->strict;
    }
    auto outerEnvBase = functionEnvBase_;
    auto outerEnvScope = functionEnvScope_;
    // `var` names are per FUNCTION, so the nested body's list must not outlive
    // it: leaving the callee's behind would make an enclosing free name look
    // like a `var` the callee declared.
    auto outerVarNames = std::move(functionVarNames_);
    functionVarNames_.clear();
    auto outerPendingParams = std::move(pendingParams_);
    pendingParams_.clear();

    // A `FunctionDecl` site is always the ordinary form — there is no syntax
    // for a declaration that is a method or an arrow — so only the expression
    // carries a kind worth reading.
    newFn.fnFlags = functionObjectFlags(
        siteFnExpr ? siteFnExpr->kind : ast::FunctionKind::Normal, isGenerator, isAsync);
    const bool bodyOk = lowerFunctionBody(params, body, newFn, isGenerator, isAsync);
    // The name's record is visible to the BODY and to nothing else — 15.2.5
    // creates it around the closure, not in the scope that wrote the
    // expression — so it leaves the stack the moment the body is lowered, and
    // before the balance check below counts what is left.
    if (nfeEnv != il::kNoValue) envScopes_.pop_back();
    for (auto& s : skippedOuterScopes) envScopes_.push_back(std::move(s));

    strictCode_ = outerStrict;
    varBindings_ = std::move(outerVarBindings);
    argumentsBinding_ = outerArgumentsBinding;
    varNativeClasses_ = std::move(outerVarNativeClasses);
    activeVarMap_ = std::move(outerActiveVarMap);
    functionRefMap_ = std::move(outerFunctionRefMap);
    currentScopeDepth_ = outerScopeDepth;
    varDeclCounter_ = outerVarDeclCounter;
    jumpStack_ = std::move(outerJumpStack);
    labelStack_ = std::move(outerLabelStack);
    currentBlockIdx_ = outerBlockIdx;
    scopeHasEnv_ = std::move(outerScopeHasEnv);
    capturedNames_ = std::move(outerCaptured);
    memoryNames_ = std::move(outerMemoryNames);
    cleanupStack_ = std::move(outerCleanupStack);
    disposeScopeStack_ = std::move(outerDisposeStack);
    currentHandler_ = outerHandler;
    currentEnvValue_ = outerEnvValue;
    entryEnvValue_ = outerEntryEnvValue;
    immutableEnvCache_ = std::move(outerImmutableEnvCache);
    currentThisValue_ = outerThisValue;
    currentFunctionIsArrow_ = outerIsArrow;
    derivedCtorThis_ = outerDerivedCtorThis;
    functionEnvBase_ = outerEnvBase;
    functionEnvScope_ = outerEnvScope;
    functionVarNames_ = std::move(outerVarNames);
    pendingParams_ = std::move(outerPendingParams);
    if (!bodyOk) {
        if (envScopes_.size() > outerEnvDepth) envScopes_.resize(outerEnvDepth);
        return std::nullopt;
    }
    if (envScopes_.size() != outerEnvDepth) {
        diags_.error(span, "internal: environment stack unbalanced after lowering " + fnName);
        return std::nullopt;
    }

    uint32_t createdFnIdx = static_cast<uint32_t>(ilModule_.functions.size());
    // NOT registered in `functionIndices_`. That map is the module's symbol
    // table — the names a reference anywhere in the module may resolve to
    // directly — and a nested function's name is not one of them: it is a
    // binding of the scope that wrote it, reached through `activeVarMap_` or
    // the environment chain like any other. Registering it put a scope-local
    // name into a module-wide table, and the two ways that was wrong are the
    // reason this line is a comment: an unrelated function's `f()` resolved to
    // a closure it cannot see, and a nested `function f` OVERWROTE a top-level
    // `f` of the same name, so every later call to the top-level one was
    // redirected to the inner one.
    ilModule_.functions.push_back(std::move(newFn));
    // Valid until the next closure is lowered, and read by exactly one caller:
    // `lowerClass`, immediately after this returns, to record which module
    // function a method NAME denotes (direct_method_table.h). A return
    // value would have been better and is not available — every caller of
    // `lowerClosure` wants the closure VALUE, and there is one of these.
    lastClosureFnIndex_ = createdFnIdx;

    // The closure captures the environment that is innermost right
    // here, at its creation site — or, for a named function expression, the
    // one-slot record built above, which chains to it. `currentEnv` cannot
    // answer that: the record left the scope stack with the body, because
    // nothing outside the closure may resolve a name through it.
    const il::ValueId enclosingEnv =
        !ilModule_.functions[createdFnIdx].needsEnv
            ? il::kNoValue
            : (nfeEnv != il::kNoValue ? nfeEnv : currentEnv(ilFn));
    il::ValueId envArg =
        enclosingEnv == il::kNoValue ? emitConstUndefined(ilFn) : enclosingEnv;
    il::ValueId res = ilFn.valueCount++;
    il::Instruction inst;
    inst.op = il::Op::CreateFunction;
    inst.type = il::Type::Dynamic;
    inst.result = res;
    inst.calleeIndex = createdFnIdx;
    // The arity a CALL adapts to. A rest parameter is not one of them: it is
    // built from whatever is left over, so counting it would have short calls
    // padded with an `undefined` that the rest array then contained.
    // Zero for a closure that owns an `arguments` object, for the reason
    // `il::Function::adaptArity` records: padding would erase the difference
    // between `f(1)` and `f(1, undefined)`, which `arguments.length` sees.
    inst.immI32 = ilModule_.functions[createdFnIdx].needsArguments
                      ? 0
                      : static_cast<int32_t>(params.size()) -
                            (params.empty() || !params.back().isRest ? 0 : 1);
    inst.operands = {envArg};
    emitInst(ilFn, inst);
    // 15.2.5 step 5, InitializeBinding: the record holds the closure it is the
    // scope of, which is what closes the cycle the recursion walks. Written
    // through the record VALUE rather than through `emitEnvSet`, because the
    // scope that owns the slot is no longer on the stack a (depth, index) pair
    // is counted against.
    if (nfeEnv != il::kNoValue) {
        il::Instruction bind;
        bind.op = il::Op::EnvSet;
        bind.type = il::Type::Void;
        bind.result = il::kNoValue;
        bind.operands = {nfeEnv, res};
        bind.envDepth = 0;
        bind.envIndex = 0;
        emitInst(ilFn, bind);
    }
    return Value{res, il::Type::Dynamic};
}

}  // namespace bronze::lower
