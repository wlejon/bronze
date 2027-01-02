// Expression lowering: the dispatcher, literals, identifier resolution and
// the unary operators. The forms with their own seams delegate to
// lower_expr_binary.cpp (the binary operator families),
// lower_expr_assign.cpp (everything that writes through a reference),
// lower_expr_cond.cpp (short-circuit joins) and lower_object.cpp (objects,
// property access, new, calls).

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include "lower/lowerer.h"

namespace bronze::lower {

std::optional<Lowerer::Value> Lowerer::lowerExpr(const ast::Expr& expr, il::Function& ilFn) {
    // Is this expression the BASE of a link in a chain already being lowered?
    // The flag is consumed here and re-set only for the base position of the
    // three link forms, so a `?.` written anywhere else — inside an argument,
    // inside an index — starts a chain of its own rather than short-circuiting
    // the enclosing one.
    const bool onSpine = spinePos_;
    spinePos_ = false;
    if (!onSpine && ast::containsOptionalLink(expr)) {
        return lowerOptionalChain(expr, ilFn);
    }

    if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(&expr)) {
        return lowerMemberAccess(mem, ilFn, onSpine);
    }

    if (const auto* call = ast::exactAs<const ast::Call*>(&expr)) {
        return lowerCall(call, ilFn, onSpine);
    }

    if (const auto* bin = ast::exactAs<const ast::Binary*>(&expr)) {
        return lowerBinary(bin, ilFn);
    }

    if (const auto* idxAccess = ast::exactAs<const ast::IndexAccess*>(&expr)) {
        return lowerIndexAccess(idxAccess, ilFn, onSpine);
    }

    if (const auto* numLit = ast::exactAs<const ast::NumberLit*>(&expr)) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ConstF64;
        inst.type = il::Type::F64;
        inst.result = res;
        inst.immF64 = numLit->value;
        emitInst(ilFn, inst);
        return Value{res, il::Type::F64};
    }

    if (const auto* strLit = ast::exactAs<const ast::StringLit*>(&expr)) {
        uint32_t keyIdx = getKeyConstantIndex(strLit->value);
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::Box;
        inst.type = il::Type::Dynamic;
        inst.boxType = il::Type::Str;
        inst.result = res;
        inst.keyIndex = keyIdx;
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    if (const auto* ident = ast::exactAs<const ast::Ident*>(&expr)) {
        // A private-environment slot rather than a binding. No identifier a
        // program can write begins with `#`, so this cannot shadow a name:
        // it is either `#x` from `#x in o` or one of the slot names the class
        // desugar synthesizes (lower_private.cpp).
        if (!ident->name.empty() && ident->name[0] == '#') {
            return emitPrivateSlotRead(ident->name, ident->span, ilFn);
        }
        // A counted function's `arguments` (il.h `argumentsIsCount`) read as
        // a value: the list, made here when the wrapper passed the count. Its
        // `.length`, `[i]` and `apply` mentions are answered without it.
        if (const std::optional<Value> args = countedArguments(*ident, ilFn)) {
            return lazyArgumentsList(*args, ilFn);
        }
        auto it = activeVarMap_.find(ident->name);
        if (it == activeVarMap_.end()) {
            if (pendingParams_.contains(ident->name)) return emitPendingParamRead(ident->name, ident->span, ilFn);
            // Global value properties (shadowable by local declarations,
            // hence checked only after the variable lookup misses).
            if (ident->name == "NaN" || ident->name == "Infinity") {
                il::ValueId res = ilFn.valueCount++;
                il::Instruction inst;
                inst.op = il::Op::ConstF64;
                inst.type = il::Type::F64;
                inst.result = res;
                inst.immF64 = ident->name == "NaN"
                                  ? std::numeric_limits<double>::quiet_NaN()
                                  : std::numeric_limits<double>::infinity();
                emitInst(ilFn, inst);
                return Value{res, il::Type::F64};
            }
            if (ident->name == "undefined") {
                il::ValueId res = ilFn.valueCount++;
                il::Instruction inst;
                inst.op = il::Op::ConstUndefined;
                inst.type = il::Type::Dynamic;
                inst.result = res;
                emitInst(ilFn, inst);
                return Value{res, il::Type::Dynamic};
            }
            // A free variable of a nested function: resolved against the
            // environments of the enclosing scopes.
            uint32_t depth = 0;
            uint32_t index = 0;
            if (currentEnvValue_ != il::kNoValue &&
                findEnclosingEnvVar(ident->name, depth, index)) {
                if (const auto number = readNumberSlot(depth, index, ilFn)) return number;
                Value cell = emitEnvGet(depth, index, ilFn);
                if (nativeManifest_) {
                    cell.nativeClass = capturedConstNativeClass(ident->name);
                }
                return cell;
            }
            // A top-level function declaration used as a value rather than
            // called: `new Point(...)`, `Point.prototype`, passing it around.
            // One object per declaration, so decorating it in one place is
            // visible in every other.
            auto fnIt = functionIndices_.find(ident->name);
            if (fnIt != functionIndices_.end()) {
                auto refIt = functionRefMap_.find(fnIt->second);
                if (refIt != functionRefMap_.end()) {
                    return refIt->second;
                }
                il::ValueId res = ilFn.valueCount++;
                il::Instruction inst;
                inst.op = il::Op::FunctionRef;
                inst.type = il::Type::Dynamic;
                inst.result = res;
                inst.calleeIndex = fnIt->second;
                if (currentBlockIdx_ == 0 || ilFn.blocks.empty()) {
                    emitInst(ilFn, inst);
                } else {
                    auto& b0 = ilFn.blocks[0];
                    if (!b0.instructions.empty() && il::isTerminator(b0.instructions.back().op)) {
                        b0.instructions.insert(b0.instructions.end() - 1, inst);
                    } else {
                        b0.instructions.push_back(inst);
                    }
                }
                Value val{res, il::Type::Dynamic};
                functionRefMap_[fnIt->second] = val;
                return val;
            }
            // A global bronze provides. The set is closed and checked HERE, at
            // compile time, so an unknown free identifier is a compile error
            // rather than a runtime miss a program could feature-test its way
            // around.
            if (isProvidedGlobal(ident->name)) {
                il::ValueId res = ilFn.valueCount++;
                il::Instruction inst;
                inst.op = il::Op::GlobalGet;
                inst.type = il::Type::Dynamic;
                inst.result = res;
                inst.keyIndex = getKeyConstantIndex(ident->name);
                emitInst(ilFn, inst);
                return Value{res, il::Type::Dynamic};
            }
            // Nothing in the ladder claims this name, and nothing here can know
            // whether the running environment does. 6.2.5.5 GetValue step 2.
            return emitReferenceError(ident->name, ident->span, ilFn);
        }
        const auto& b = varBindings_[it->second];
        // An uninitialized binding whose slot carries the marker is the
        // language's dead zone, and 9.1.1.1.6 answers it at the moment of the
        // READ — so it is lowered, not refused. What is left here is bronze's
        // own gap: a binding with no value and no slot to hold a marker in,
        // which no run can turn into an answer.
        const bool tdzChecked =
            b.inEnv && envSlotIsLexical(envDepthOf(b.envScopeIndex), b.envSlot);
        if (!b.isInitialized && !tdzChecked) {
            if (b.isConst) {
                diags_.error(ident->span, "use of 'const' binding before initialization");
            } else {
                diags_.error(ident->span, "use of 'let' binding before initialization");
            }
            return std::nullopt;
        }
        if (b.inEnv && b.isConst) {
            if (const auto number = readNumberSlot(envDepthOf(b.envScopeIndex), b.envSlot, ilFn)) return number;
        }
        Value bound = readBinding(b, ilFn);
        if (nativeManifest_) {
            auto itCls = varNativeClasses_.find(it->second);
            if (itCls != varNativeClasses_.end()) {
                bound.nativeClass = itCls->second;
            }
        }
        return bound;
    }

    if (const auto* boolLit = ast::exactAs<const ast::BoolLit*>(&expr)) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ConstBool;
        inst.type = il::Type::Bool;
        inst.result = res;
        inst.immI32 = boolLit->value ? 1 : 0;
        emitInst(ilFn, inst);
        return Value{res, il::Type::Bool};
    }

    if (ast::exactAs<const ast::NullLit*>(&expr)) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ConstNull;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    if (ast::exactAs<const ast::UndefinedLit*>(&expr)) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ConstUndefined;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    if (ast::exactAs<const ast::ThisExpr*>(&expr)) {
        if (!emitThisBindingCheck(&expr, expr.span, ilFn)) return std::nullopt;
        return lowerThisValue(expr.span, ilFn);
    }

    // A BigInt literal is a BOXED value and always has been one — there is no
    // unboxed BigInt in the IL, the way there is an unboxed f64. That is what
    // guarantees a typed numeric path can never meet one: the only type it can
    // have is Dynamic, so every operator over it takes the dynamic route.
    if (const auto* bigLit = ast::exactAs<const ast::BigIntLit*>(&expr)) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ConstBigInt;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.keyIndex = getKeyConstantIndex(bigLit->digits);
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    if (const auto* superCall = ast::exactAs<const ast::SuperCall*>(&expr)) {
        return lowerSuperCall(superCall, ilFn);
    }

    if (const auto* superMem = ast::exactAs<const ast::SuperMember*>(&expr)) {
        return lowerSuperMember(superMem, ilFn);
    }

    // A regular expression literal evaluates to a FRESH RegExp every time it
    // is reached (13.2.7.3: RegExpCreate of the literal's two strings), so two
    // evaluations in a loop never share a `lastIndex`, and it is the intrinsic
    // constructor's object whatever a program has bound to the name `RegExp`.
    // It is one call of the runtime's literal entry with the two strings
    // (builtin_regexp_exec.cpp bronze_regexp_literal), which keeps the pattern
    // compiled for the source string and allocates the object: no global
    // read, no [[Construct]] protocol.
    if (const auto* re = ast::exactAs<const ast::RegExpLit*>(&expr)) {
        auto emitStr = [&](const std::string& text) {
            il::ValueId res = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::Box;
            inst.type = il::Type::Dynamic;
            inst.boxType = il::Type::Str;
            inst.result = res;
            inst.keyIndex = getKeyConstantIndex(text);
            emitInst(ilFn, inst);
            return res;
        };
        const il::ValueId patternId = emitStr(re->pattern);
        const il::ValueId flagsId = emitStr(re->flags);
        const uint32_t fnIdx = registerExternalFunction("bronze_regexp_literal", il::Type::Dynamic,
                                                        {il::Type::Dynamic, il::Type::Dynamic});
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::Call;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.calleeIndex = fnIdx;
        inst.operands = {patternId, flagsId};
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    // A template: its quasis and the ToString of each substitution, joined.
    if (const auto* tmpl = ast::exactAs<const ast::TemplateLit*>(&expr)) {
        auto emitStr = [&](const std::string& text) {
            il::ValueId res = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::Box;
            inst.type = il::Type::Dynamic;
            inst.boxType = il::Type::Str;
            inst.result = res;
            inst.keyIndex = getKeyConstantIndex(text);
            emitInst(ilFn, inst);
            return Value{res, il::Type::Dynamic};
        };
        // 13.2.8.6 spells a substitution as ToString, which is NOT the `+`
        // below with a string on the left. Both reach ToPrimitive for an
        // object operand and they ask it for different hints — ToString asks
        // for "string" and 13.15.3 asks for none — so `${o}` and `'' + o`
        // disagree for an object that defines both `toString` and `valueOf`,
        // and the `+` chain alone would have answered `valueOf`'s.
        //
        // When the template has two pieces or more, a Number substitution
        // passes its `to.string` unconverted (kToStrKeepNumber) and the join
        // converts it, which runs nothing either.
        size_t pieceCount = tmpl->exprs.size();
        for (const auto& q : tmpl->quasis) pieceCount += q.empty() ? 0 : 1;
        const bool joined = pieceCount >= 2;
        auto emitToString = [&](Value v) {
            il::ValueId res = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::ToStr;
            inst.type = il::Type::Dynamic;
            inst.result = res;
            inst.operands = {v.id};
            if (joined) inst.immI32 = il::kToStrKeepNumber;
            emitInst(ilFn, inst);
            return Value{res, il::Type::Dynamic};
        };

        // The pieces in order, each a String (or a Number, above) by the
        // time it is one: a quasi is, and a substitution is converted where
        // 13.2.8.6 converts it, straight after its own evaluation and before
        // the next one's. Joining them is then observable by nobody, so it is
        // one `concat.n` after the last piece, which allocates the result
        // once at its length (bronze_concat_template).
        std::vector<Value> pieces;
        if (!tmpl->quasis.empty() && !tmpl->quasis[0].empty()) pieces.push_back(emitStr(tmpl->quasis[0]));
        for (size_t i = 0; i < tmpl->exprs.size(); ++i) {
            auto sub = lowerExpr(*tmpl->exprs[i], ilFn);
            if (!sub) return std::nullopt;
            pieces.push_back(emitToString(boxValueIfNeeded(*sub, ilFn)));
            if (i + 1 < tmpl->quasis.size() && !tmpl->quasis[i + 1].empty()) {
                pieces.push_back(emitStr(tmpl->quasis[i + 1]));
            }
        }
        if (pieces.empty()) return emitStr(std::string());
        if (pieces.size() == 1) return pieces[0];
        il::Instruction join;
        join.op = il::Op::ConcatN;
        join.type = il::Type::Dynamic;
        join.result = ilFn.valueCount++;
        for (const Value& piece : pieces) join.operands.push_back(piece.id);
        emitInst(ilFn, join);
        return Value{join.result, il::Type::Dynamic};
    }

    if (const auto* tagged = ast::exactAs<const ast::TaggedTemplate*>(&expr)) {
        const auto& tpl = *tagged->templateLit;
        // 13.2.8.4 GetTemplateObject keeps ONE template object per site, for
        // the life of the program: a tag called twice from the same `` t`x` ``
        // is handed the same frozen object both times, which is what lets a tag
        // memoize on it (the styled-components idiom, and the reason the
        // specification bothers to say so). So the site owns a cache cell, and
        // the arrays below are built only on the call that finds it cold —
        // the branch is what keeps a tagged template in a loop from allocating
        // four objects per iteration to throw three of them away.
        const int32_t templateSite = static_cast<int32_t>(templateSiteCounter_++);
        const size_t entryBlockIdx = currentBlockIdx_;
        il::BlockId bBuild = createBlock(ilFn);
        il::BlockId bJoin = createBlock(ilFn);

        il::ValueId cachedId = ilFn.valueCount++;
        il::Instruction cachedInst;
        cachedInst.op = il::Op::TemplateCached;
        cachedInst.type = il::Type::Dynamic;
        cachedInst.result = cachedId;
        cachedInst.immI32 = templateSite;
        cachedInst.span = tagged->span;
        emitInst(ilFn, cachedInst);

        il::ValueId coldId = ilFn.valueCount++;
        il::Instruction coldInst;
        coldInst.op = il::Op::IsNullish;
        coldInst.type = il::Type::Bool;
        coldInst.result = coldId;
        coldInst.operands = {cachedId};
        emitInst(ilFn, coldInst);

        il::ValueId joinedId = ilFn.valueCount++;
        ilFn.blocks[bJoin].params.push_back({joinedId, il::Type::Dynamic});

        il::Instruction brInst;
        brInst.op = il::Op::Branch;
        brInst.type = il::Type::Void;
        brInst.result = il::kNoValue;
        brInst.operands = {coldId};
        brInst.target = il::BlockTarget{.block = bBuild, .args = {}};
        brInst.elseTarget = il::BlockTarget{.block = bJoin, .args = {cachedId}};
        ilFn.blocks[entryBlockIdx].instructions.push_back(brInst);

        // Nothing between here and the join reads or writes a binding — the
        // arrays are built from compile-time string constants — so the two
        // arms need no variable-state reconciliation, which is the whole
        // reason this branch can be written without an `ExprJoin`. The tag and
        // the substitutions are evaluated AFTER the join, where they run on
        // every call as 13.2.8.6 requires.
        setCurrentBlock(bBuild);
        il::ValueId cookedArr = ilFn.valueCount++;
        il::Instruction createCooked;
        createCooked.op = il::Op::CreateArray;
        createCooked.type = il::Type::Dynamic;
        createCooked.result = cookedArr;
        createCooked.immI32 = static_cast<int32_t>(tpl.quasis.size());
        emitInst(ilFn, createCooked);

        for (size_t i = 0; i < tpl.quasis.size(); ++i) {
            il::ValueId strId = il::kNoValue;
            if (std::find(tpl.uncooked.begin(), tpl.uncooked.end(), i) != tpl.uncooked.end()) {
                strId = emitConstUndefined(ilFn);
            } else {
                strId = ilFn.valueCount++;
                il::Instruction sInst;
                sInst.op = il::Op::Box;
                sInst.type = il::Type::Dynamic;
                sInst.boxType = il::Type::Str;
                sInst.result = strId;
                sInst.keyIndex = getKeyConstantIndex(tpl.quasis[i]);
                emitInst(ilFn, sInst);
            }

            il::Instruction setInst;
            setInst.op = il::Op::PropSet;
            setInst.type = il::Type::Void;
            setInst.result = il::kNoValue;
            setInst.operands = {cookedArr, strId};
            setInst.keyIndex = getKeyConstantIndex(std::to_string(i));
            setInst.icIndex = il::Instruction::kNoIcSite;
            // Defined, not assigned (13.2.8.4 GetTemplateObject), like an
            // array literal's elements (il.h kWriteLiteralElement).
            setInst.immI32 = il::kWriteLiteralElement;
            emitInst(ilFn, setInst);
        }

        il::ValueId rawArr = ilFn.valueCount++;
        il::Instruction createRaw;
        createRaw.op = il::Op::CreateArray;
        createRaw.type = il::Type::Dynamic;
        createRaw.result = rawArr;
        createRaw.immI32 = static_cast<int32_t>(tpl.rawQuasis.size());
        emitInst(ilFn, createRaw);

        for (size_t i = 0; i < tpl.rawQuasis.size(); ++i) {
            uint32_t keyIdx = getKeyConstantIndex(tpl.rawQuasis[i]);
            il::ValueId strId = ilFn.valueCount++;
            il::Instruction sInst;
            sInst.op = il::Op::Box;
            sInst.type = il::Type::Dynamic;
            sInst.boxType = il::Type::Str;
            sInst.result = strId;
            sInst.keyIndex = keyIdx;
            emitInst(ilFn, sInst);

            il::Instruction setInst;
            setInst.op = il::Op::PropSet;
            setInst.type = il::Type::Void;
            setInst.result = il::kNoValue;
            setInst.operands = {rawArr, strId};
            setInst.keyIndex = getKeyConstantIndex(std::to_string(i));
            setInst.icIndex = il::Instruction::kNoIcSite;
            // Defined, not assigned (13.2.8.4 GetTemplateObject), like an
            // array literal's elements (il.h kWriteLiteralElement).
            setInst.immI32 = il::kWriteLiteralElement;
            emitInst(ilFn, setInst);
        }

        il::ValueId templateObj = ilFn.valueCount++;
        il::Instruction tplInst;
        tplInst.op = il::Op::TemplateObject;
        tplInst.type = il::Type::Dynamic;
        tplInst.result = templateObj;
        tplInst.operands = {cookedArr, rawArr};
        tplInst.immI32 = templateSite;
        emitInst(ilFn, tplInst);

        il::Instruction jmpInst;
        jmpInst.op = il::Op::Jump;
        jmpInst.type = il::Type::Void;
        jmpInst.result = il::kNoValue;
        jmpInst.target = il::BlockTarget{.block = bJoin, .args = {templateObj}};
        emitInst(ilFn, jmpInst);

        setCurrentBlock(bJoin);

        const auto tag = lowerCallee(*tagged->tag, ilFn, /*onSpine=*/false);
        if (!tag) return std::nullopt;

        std::vector<il::ValueId> callArgs;
        callArgs.push_back(joinedId);

        for (const auto& subExpr : tpl.exprs) {
            auto subVal = lowerExpr(*subExpr, ilFn);
            if (!subVal) return std::nullopt;
            callArgs.push_back(boxValueIfNeeded(*subVal, ilFn).id);
        }

        // The template object plus one argument per substitution: a template
        // with sixteen or more `${}`s is past the fixed-operand helpers
        // (`kFixedArgOperandLimit`) and hands the tag an array instead.
        std::vector<il::ValueId> callOperands;
        callOperands.push_back(tag->fn.id);
        callOperands.push_back(tag->receiver.id);
        const bool asArray = callArgs.size() > kFixedArgOperandLimit;
        if (asArray) {
            callOperands.push_back(emitValuesAsArray(callArgs, ilFn).id);
        } else {
            callOperands.insert(callOperands.end(), callArgs.begin(), callArgs.end());
        }

        il::ValueId callRes = ilFn.valueCount++;
        il::Instruction callInst;
        callInst.op = asArray ? il::Op::DynamicCallSpread : il::Op::DynamicCall;
        callInst.type = il::Type::Dynamic;
        callInst.result = callRes;
        callInst.operands = std::move(callOperands);
        emitInst(ilFn, callInst);
        return Value{callRes, il::Type::Dynamic};
    }

    if (ast::exactAs<const ast::NewTargetExpr*>(&expr)) return lowerNewTargetValue(ilFn);

    // 13.3.12 `import.meta`. What it MEANS is a fact about the module the
    // expression sits in, and the linker recorded that on the span: every
    // expression carries its owning file id, so the URL is resolved here at
    // compile time and travels as a key constant like any other string. There
    // is nothing left for the runtime to look up — only to hand back the same
    // object for the same index every time, which is the identity 16.2.1.10
    // requires within one module.
    if (const auto* meta = ast::exactAs<const ast::ImportMetaExpr*>(&expr)) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::ImportMeta;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        // The entry is marked, for `import.meta.main` (bronze_import_meta).
        inst.keyIndex = getKeyConstantIndex((meta->span.file == 0 ? "main " : "") +
                                            moduleUrl(meta->span.file));
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    if (const auto* objLit = ast::exactAs<const ast::ObjectLit*>(&expr)) {
        return lowerObjectLit(objLit, ilFn);
    }

    if (const auto* destr = ast::exactAs<const ast::DestructuringAssign*>(&expr)) {
        return lowerDestructuringAssign(destr, ilFn);
    }

    // A spread reaching the dispatcher is a spread somewhere no container is
    // being built: every legal position handles it before lowering the
    // element, so this is the "'...' here means nothing" case.
    if (const auto* spread = ast::exactAs<const ast::SpreadElement*>(&expr)) {
        diags_.error(spread->span,
                     "unsupported construct: '...' outside an argument list, an array "
                     "literal or an object literal");
        return std::nullopt;
    }

    if (const auto* arrLit = ast::exactAs<const ast::ArrayLit*>(&expr)) {
        return lowerArrayLit(arrLit, ilFn);
    }

    if (const auto* fnExpr = ast::exactAs<const ast::FunctionExpr*>(&expr)) {
        // Reached only where NO surrounding syntax named it — every
        // NamedEvaluation position goes through `lowerNamedEvaluation` instead —
        // so an anonymous function here really has `name === ""` (10.2.9 step 4
        // via OrdinaryFunctionCreate's default).
        // The one site that reaches `lowerClosure` for a function EXPRESSION
        // evaluated as an expression, which is what makes it the one site that
        // may bind the function's own name inside it (15.2.5). A method's
        // FunctionExpr also carries a name and is lowered from
        // `lower_object`/`lower_class` instead — its name is a property key
        // and binds nothing in the body.
        return lowerClosure(*fnExpr, fnExpr->name, fnExpr->name, fnExpr->params,
                            fnExpr->returnType, fnExpr->body, fnExpr->span, ilFn,
                            fnExpr->isArrow, /*bindsOwnName=*/true);
    }

    if (const auto* clsExpr = ast::exactAs<const ast::ClassExpr*>(&expr)) {
        return lowerClassExpr(clsExpr, ilFn);
    }

    if (const auto* yield = ast::exactAs<const ast::YieldExpr*>(&expr)) {
        if (yield->isAwait) return lowerAwait(*yield, ilFn);
        return yield->delegate ? lowerYieldStar(*yield, ilFn) : lowerYield(*yield, ilFn);
    }
    if (const auto* di = ast::exactAs<const ast::DynamicImportExpr*>(&expr)) {
        auto specOpt = lowerExpr(*di->specifier, ilFn);
        if (!specOpt) return std::nullopt;
        Value specVal = boxValueIfNeeded(*specOpt, ilFn);
        std::optional<Value> optionsOpt = di->options ? lowerExpr(*di->options, ilFn) : Value{emitConstUndefined(ilFn), il::Type::Dynamic};
        if (!optionsOpt) return std::nullopt;
        Value optionsVal = boxValueIfNeeded(*optionsOpt, ilFn);
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::DynamicImport;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.operands = {specVal.id, optionsVal.id};
        // The importer's URL, the same key `import.meta` reads: the runtime
        // hands it to the host as the base for a relative specifier.
        inst.keyIndex = getKeyConstantIndex(moduleUrl(di->span.file));
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }

    if (const auto* un = ast::exactAs<const ast::Unary*>(&expr)) {
        if (un->op == ast::UnaryOp::Not) {
            Value condVal = lowerCondition(*un->operand, ilFn);
            il::ValueId falseVal = ilFn.valueCount++;
            il::Instruction falseInst;
            falseInst.op = il::Op::ConstBool;
            falseInst.type = il::Type::Bool;
            falseInst.result = falseVal;
            falseInst.immI32 = 0;
            emitInst(ilFn, falseInst);

            il::ValueId res = ilFn.valueCount++;
            il::Instruction cmpInst;
            cmpInst.op = il::Op::CmpEq;
            cmpInst.type = il::Type::Bool;
            cmpInst.result = res;
            cmpInst.operands = {condVal.id, falseVal};
            emitInst(ilFn, cmpInst);
            return Value{res, il::Type::Bool};
        }
        if (un->op == ast::UnaryOp::Negate) {
            auto valOpt = lowerExpr(*un->operand, ilFn);
            if (!valOpt) return std::nullopt;
            // A boxed operand keeps its box: 13.5.5 is ToNumeric, not
            // ToNumber, so `-(1n)` is a BigInt and unboxing to f64 would have
            // thrown on the way to producing the wrong type.
            if (valOpt->type == il::Type::Dynamic) {
                il::ValueId dres = ilFn.valueCount++;
                il::Instruction dinst;
                dinst.op = il::Op::Neg;
                dinst.type = il::Type::Dynamic;
                dinst.result = dres;
                dinst.operands = {valOpt->id};
                emitInst(ilFn, dinst);
                return Value{dres, il::Type::Dynamic};
            }
            Value val = unboxValueIfNeeded(*valOpt, il::Type::F64, ilFn);
            // Negation, not `0 - x`: IEEE-754 makes 0 - 0 positive zero, so the
            // subtraction spelling printed `-0` as `0` — the sign of zero is
            // observable, and `Object.is(-0, 0)` is false in the language.
            il::ValueId res = ilFn.valueCount++;
            il::Instruction negInst;
            negInst.op = il::Op::Neg;
            negInst.type = il::Type::F64;
            negInst.result = res;
            negInst.operands = {val.id};
            emitInst(ilFn, negInst);
            return Value{res, il::Type::F64};
        }
        if (un->op == ast::UnaryOp::Posate) {
            auto valOpt = lowerExpr(*un->operand, ilFn);
            if (!valOpt) return std::nullopt;
            return unboxValueIfNeeded(*valOpt, il::Type::F64, ilFn);
        }
        if (un->op == ast::UnaryOp::BitNot) {
            auto valOpt = lowerExpr(*un->operand, ilFn);
            if (!valOpt) return std::nullopt;
            // A boxed operand takes the one op that exists for it. The xor
            // spelling below is a MIXING TypeError on a BigInt — -1 is a
            // Number — so `~x` for an untyped `x` cannot be written as one.
            if (valOpt->type == il::Type::Dynamic) {
                il::ValueId dres = ilFn.valueCount++;
                il::Instruction dinst;
                dinst.op = il::Op::BitNot;
                dinst.type = il::Type::Dynamic;
                dinst.result = dres;
                dinst.operands = {valOpt->id};
                emitInst(ilFn, dinst);
                return Value{dres, il::Type::Dynamic};
            }
            // `~x` is -ToInt32(x) - 1, which is the one's complement, which
            // is `x ^ -1`. Spelled as the xor rather than as its own op:
            // the language defines it over the same ToInt32'd int32 the
            // binary operators use, so it is that family and not a new one.
            il::ValueId allOnes = ilFn.valueCount++;
            il::Instruction onesInst;
            onesInst.op = il::Op::ConstI32;
            onesInst.type = il::Type::I32;
            onesInst.result = allOnes;
            onesInst.immI32 = -1;
            emitInst(ilFn, onesInst);
            return emitBitwise(il::Op::BitXor, *valOpt, Value{allOnes, il::Type::I32}, ilFn);
        }
        if (un->op == ast::UnaryOp::TypeOf) {
            // 13.5.3 step 1: `typeof` of an UNRESOLVABLE reference is the
            // string "undefined", not an error and not a throw. This is the
            // universal feature-detection idiom, and it is the one position in
            // the language where a free name is not a question about the
            // environment — so it gets no warning either. Bare form only:
            // `typeof x.y` still evaluates `x` and throws.
            //
            // Asked at RUN TIME rather than folded to "undefined" here, and
            // the reason is the same one `name.resolve` exists for: a property
            // of the global object is a global binding, so `globalThis.x = 1`
            // makes `typeof x` "number", and a constant folded at compile time
            // would be answering a question the program had not finished
            // asking. The soft flag is what keeps it a read and not a throw.
            //
            // A HOST global no binding of the program holds is asked the same
            // way: the page can delete it (`delete window.screen`), after
            // which it is as unresolvable as a name never provided, and
            // `typeof screen` is "undefined" where a bare read throws.
            const auto* operandIdent = ast::exactAs<const ast::Ident*>(un->operand.get());
            const bool hostOnly = operandIdent && hostGlobals_.contains(operandIdent->name) &&
                                  writesGlobalObject(operandIdent->name) &&
                                  operandIdent->name != "undefined";
            if (operandIdent && (hostOnly || !resolvesName(operandIdent->name))) {
                il::ValueId probe = ilFn.valueCount++;
                il::Instruction probeInst;
                probeInst.op = il::Op::ResolveName;
                probeInst.type = il::Type::Dynamic;
                probeInst.result = probe;
                probeInst.keyIndex = getKeyConstantIndex(operandIdent->name);
                probeInst.immI32 = 1;  // soft: answer undefined, never throw
                emitInst(ilFn, probeInst);

                il::ValueId res = ilFn.valueCount++;
                il::Instruction typeInst;
                typeInst.op = il::Op::TypeOf;
                typeInst.type = il::Type::Dynamic;
                typeInst.result = res;
                typeInst.operands = {probe};
                emitInst(ilFn, typeInst);
                return Value{res, il::Type::Dynamic};
            }
            auto valOpt = lowerExpr(*un->operand, ilFn);
            if (!valOpt) return std::nullopt;
            Value boxed = boxValueIfNeeded(*valOpt, ilFn);
            il::ValueId res = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::TypeOf;
            inst.type = il::Type::Dynamic;
            inst.result = res;
            inst.operands = {boxed.id};
            emitInst(ilFn, inst);
            return Value{res, il::Type::Dynamic};
        }
        if (un->op == ast::UnaryOp::Void) {
            // The operand is evaluated and its value dropped, which in SSA
            // is simply not using it. What `void` contributes is the
            // undefined, and it contributes nothing else.
            if (!lowerExpr(*un->operand, ilFn)) return std::nullopt;
            il::ValueId res = ilFn.valueCount++;
            il::Instruction inst;
            inst.op = il::Op::ConstUndefined;
            inst.type = il::Type::Dynamic;
            inst.result = res;
            emitInst(ilFn, inst);
            return Value{res, il::Type::Dynamic};
        }
        if (un->op == ast::UnaryOp::Delete) return lowerDelete(*un, ilFn);
        if (un->op == ast::UnaryOp::PreInc || un->op == ast::UnaryOp::PreDec ||
            un->op == ast::UnaryOp::PostInc || un->op == ast::UnaryOp::PostDec) {
            return lowerUpdate(*un, ilFn);
        }
        // Every `UnaryOp` above is handled, so this is unreachable today —
        // and that is exactly why it is here. Falling out of this `if` drops
        // into the dispatcher's generic "unsupported AST expression" at the
        // bottom, which names nothing; the house rule is that an unimplemented
        // construct is diagnosed BY NAME, and the next operator added to the
        // enum must not silently inherit the anonymous error.
        diags_.error(un->span, "unsupported unary operator: " +
                                   std::string(ast::unaryOpName(un->op)));
        return std::nullopt;
    }

    if (const auto* tern = ast::exactAs<const ast::Ternary*>(&expr)) {
        return lowerTernary(tern, ilFn);
    }

    if (const auto* newExpr = ast::exactAs<const ast::NewExpr*>(&expr)) {
        return lowerNewExpr(newExpr, ilFn);
    }

    diags_.error(expr.span, "unsupported AST expression");
    return std::nullopt;
}

std::optional<Lowerer::Value> Lowerer::lowerThisValue(Span /*span*/, il::Function& ilFn) {
    if (currentFunctionIsArrow_) {
        uint32_t depth = 0;
        uint32_t index = 0;
        if (currentEnvValue_ != il::kNoValue && findEnclosingEnvVar("this", depth, index)) {
            return emitEnvGet(depth, index, ilFn);
        }
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::GlobalGet;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.keyIndex = getKeyConstantIndex("globalThis");
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }
    if (currentThisValue_ == il::kNoValue) {
        il::ValueId res = ilFn.valueCount++;
        il::Instruction inst;
        inst.op = il::Op::GlobalGet;
        inst.type = il::Type::Dynamic;
        inst.result = res;
        inst.keyIndex = getKeyConstantIndex("globalThis");
        emitInst(ilFn, inst);
        return Value{res, il::Type::Dynamic};
    }
    // A derived constructor's receiver is whatever `super()` last stored
    // (lower_function.cpp's prologue): the binding, not the parameter.
    if (derivedCtorThis_) {
        return boxValueIfNeeded(readBinding(varBindings_[activeVarMap_.at("this")], ilFn), ilFn);
    }
    return Value{currentThisValue_, il::Type::Dynamic};
}

}  // namespace bronze::lower
