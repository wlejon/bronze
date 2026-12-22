// Calls of the global builtins (`Math.*`, `Number.*`, `String(x)`,
// `isNaN`, ...) as symbolic expressions: the receivers the symbolic builder
// knows without a function body to inline.
#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {

BVNodeId makeFloatBool64(BVContext& ctx, BVNodeId cond1) {
    return ctx.make_ite(cond1, makeF64ConstNode(ctx, 1.0), ctx.make_const(0, 64));
}

}  // namespace

bool evalGlobalMethodCallSymbolic(BVContext& ctx,
                                  SymbolicHeapTable& heapTable,
                                  SymbolicHeapState& heap,
                                  const std::string& globalName,
                                  const std::string& method,
                                  const std::vector<il::ValueId>& operands,
                                  const std::vector<BVNodeId>& opVals,
                                  il::ValueId resultId,
                                  BVNodeId& outVal,
                                  std::vector<BVNodeId>* outArrayLiteral,
                                  std::string* outErr) {
    BVNodeId zero64 = ctx.make_const(0, 64);
    BVNodeId one64 = ctx.make_const(1, 64);
    BVNodeId allOnes64 = ctx.make_const(~uint64_t{0}, 64);
    const bool floatMode = heapTable.isFloatMode();

    if (method.empty()) {
        size_t dot = globalName.find('.');
        if (dot != std::string::npos) {
            std::vector<il::ValueId> sOps{operands.empty() ? 0 : operands[0]};
            std::vector<BVNodeId> sVals{zero64};
            for (size_t k = 2; k < operands.size() && k < opVals.size(); ++k) {
                sOps.push_back(operands[k]);
                sVals.push_back(opVals[k]);
            }
            return evalGlobalMethodCallSymbolic(ctx, heapTable, heap, globalName.substr(0, dot),
                                                globalName.substr(dot + 1), sOps, sVals,
                                                resultId, outVal, outArrayLiteral, outErr);
        }
        if (globalName == "Error" || globalName == "RangeError" ||
            globalName == "TypeError" || globalName == "SyntaxError") {
            outVal = heap.createLocalObject(heapTable, resultId);
            return true;
        }
        if (globalName == "String" && heapTable.numericParams() &&
            (operands.size() < 3 || !heap.isStringValue(operands[2]))) {
            // Handled, with an error: a false return would let the call fall
            // through to the generic paths, which pass the number through.
            if (outErr) *outErr = kNumberToStringReason;
            return true;
        }
        if (globalName == "Boolean" && operands.size() >= 3 && opVals.size() >= 3 &&
            !heap.isStringValue(operands[2])) {
            // ToBoolean of a number: false for 0 (and NaN), not the number.
            if (floatMode) {
                BVNodeId nonZero = ctx.make_binary(BVOp::FNe, opVals[2], makeF64ConstNode(ctx, 0.0), 1);
                BVNodeId notNaN = ctx.make_binary(BVOp::FEq, opVals[2], opVals[2], 1);
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::And, nonZero, notNaN, 1));
            } else {
                outVal = ctx.make_ite(ctx.make_binary(BVOp::Ne, opVals[2], zero64, 1), one64, zero64);
            }
            return true;
        }
        if (globalName == "String" || globalName == "Number" || globalName == "Boolean" ||
            globalName == "Object") {
            outVal = (opVals.size() >= 3) ? opVals[2] : zero64;
            if (operands.size() >= 3) heap.propagateAlias(operands[2], resultId);
            return true;
        }
        if (globalName == "isFinite") {
            if (floatMode && opVals.size() >= 3) {
                BVNodeId posInf = makeF64ConstNode(ctx, std::numeric_limits<double>::infinity());
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::FLt, ctx.make_unary(BVOp::FAbs, opVals[2], 64), posInf, 1));
                return true;
            }
            outVal = one64;
            return true;
        }
        if (globalName == "isNaN") {
            if (floatMode && opVals.size() >= 3) {
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::FNe, opVals[2], opVals[2], 1));
                return true;
            }
            outVal = zero64;
            return true;
        }
        if (globalName == "Array" || globalName == "Uint8Array" || globalName == "Int32Array" ||
            globalName == "Uint32Array" || globalName == "Float64Array") {
            outVal = heap.createLocalObject(heapTable, resultId);
            heap.evalPropSet(heapTable, resultId, "length", (opVals.size() >= 3) ? opVals[2] : zero64);
            return true;
        }
        return false;
    }

    if (globalName == "Math") {
        BVNodeId nan64 = floatMode ? makeF64ConstNode(ctx, std::numeric_limits<double>::quiet_NaN()) : zero64;
        if (method == "abs") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                outVal = nan64;
                return true;
            }
            BVNodeId a = opVals[1];
            if (floatMode) {
                outVal = ctx.make_unary(BVOp::FAbs, a, 64);
                return true;
            }
            outVal = ctx.make_ite(ctx.make_binary(BVOp::Slt, a, zero64),
                                  ctx.make_unary(BVOp::Neg, a), a);
            return true;
        }
        if (method == "min" || method == "max") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                const double inf = std::numeric_limits<double>::infinity();
                outVal = makeF64ConstNode(ctx, (method == "min") ? inf : -inf);
                return true;
            }
            BVNodeId acc = opVals[1];
            for (size_t k = 2; k < opVals.size(); ++k) {
                if (floatMode) {
                    // ECMA-262 §21.3.2.24/25: NaN propagates (unlike IEEE-754 minNum/maxNum);
                    // -0.0 < +0.0 is already handled by BVOp::FMin/FMax.
                    BVNodeId anyNan = ctx.make_binary(
                        BVOp::Or, ctx.make_binary(BVOp::FNe, acc, acc, 1),
                        ctx.make_binary(BVOp::FNe, opVals[k], opVals[k], 1), 1);
                    BVNodeId ord = ctx.make_binary((method == "min") ? BVOp::FMin : BVOp::FMax, acc, opVals[k], 64);
                    acc = ctx.make_ite(anyNan, nan64, ord);
                } else {
                    BVNodeId pick = (method == "min")
                                        ? ctx.make_binary(BVOp::Slt, opVals[k], acc)
                                        : ctx.make_binary(BVOp::Slt, acc, opVals[k]);
                    acc = ctx.make_ite(pick, opVals[k], acc);
                }
            }
            outVal = acc;
            return true;
        }
        if (method == "imul") {
            if (opVals.size() < 3) { outVal = zero64; return true; }
            BVNodeId a32 = floatMode ? evalFloatToInt32Node(ctx, opVals[1]) : ctx.make_extract(opVals[1], 31, 0);
            BVNodeId b32 = floatMode ? evalFloatToInt32Node(ctx, opVals[2]) : ctx.make_extract(opVals[2], 31, 0);
            BVNodeId prod32 = ctx.make_binary(BVOp::Mul, a32, b32);
            outVal = floatMode ? ctx.make_unary(BVOp::SiToFp, prod32, 64) : ctx.make_sext(prod32, 32);
            return true;
        }
        if (method == "sign") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                outVal = nan64;
                return true;
            }
            BVNodeId a = opVals[1];
            if (floatMode) {
                outVal = ctx.make_ite(
                    ctx.make_binary(BVOp::FNe, a, a, 1), a,
                    ctx.make_ite(ctx.make_binary(BVOp::FEq, a, zero64, 1), a,
                                 ctx.make_ite(ctx.make_binary(BVOp::FLt, a, zero64, 1),
                                              makeF64ConstNode(ctx, -1.0), makeF64ConstNode(ctx, 1.0))));
                return true;
            }
            BVNodeId isNeg = ctx.make_binary(BVOp::Slt, a, zero64);
            BVNodeId isPos = ctx.make_binary(BVOp::Slt, zero64, a);
            outVal = ctx.make_ite(isNeg, allOnes64, ctx.make_ite(isPos, one64, zero64));
            return true;
        }
        if (method == "clz32") {
            if (opVals.size() < 2) {
                outVal = floatMode ? makeF64ConstNode(ctx, 32.0) : ctx.make_const(32, 64);
                return true;
            }
            BVNodeId in64 = floatMode ? ctx.make_sext(evalFloatToInt32Node(ctx, opVals[1]), 32) : opVals[1];
            BVNodeId clz = makeClz32Symbolic(ctx, in64);
            outVal = floatMode ? ctx.make_unary(BVOp::SiToFp, ctx.make_extract(clz, 31, 0), 64) : clz;
            return true;
        }
        if (method == "log2" && opVals.size() >= 2 && !floatMode) {
            outVal = ctx.make_binary(BVOp::Sub, ctx.make_const(31, 64),
                                     makeClz32Symbolic(ctx, opVals[1]));
            return true;
        }
        if (method == "pow" && opVals.size() >= 3) {
            bool ok = false;
            outVal = floatMode ? evalFloatPowSymbolic(ctx, opVals[1], opVals[2], ok)
                               : evalPowSymbolic(ctx, opVals[1], opVals[2], ok,
                                                 heapTable.domainMin(), heapTable.domainMax());
            if (!ok && outErr) *outErr = "unsupported symbolic Math.pow";
            return true;
        }
        if (method == "floor" || method == "ceil") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                outVal = nan64;
                return true;
            }
            if (floatMode) {
                outVal = (method == "ceil") ? evalFloatCeilSymbolic(ctx, opVals[1])
                                            : evalFloatFloorSymbolic(ctx, opVals[1]);
                return true;
            }
            outVal = evalFloorOrCeilSymbolic(ctx, heap, operands[1], opVals[1], method == "ceil",
                                             heapTable.domainMin(), heapTable.domainMax());
            return true;
        }
        if (method == "trunc") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                outVal = nan64;
                return true;
            }
            if (floatMode) {
                outVal = evalFloatTruncSymbolic(ctx, opVals[1]);
                return true;
            }
            outVal = opVals[1];
            return true;
        }
        if (method == "round") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                outVal = nan64;
                return true;
            }
            if (floatMode) {
                outVal = evalFloatRoundSymbolic(ctx, opVals[1]);
                return true;
            }
            if (operands.size() >= 2 && heap.divResults.count(operands[1])) {
                if (outErr) *outErr = "unsupported fractional Math.round";
                return true;
            }
            outVal = opVals[1];
            return true;
        }
        if (method == "fround") {
            if (opVals.size() < 2) {
                if (!floatMode) return false;
                outVal = nan64;
                return true;
            }
            if (floatMode) {
                outVal = ctx.make_unary(BVOp::FpExt, ctx.make_unary(BVOp::FpTrunc, opVals[1], 32), 64);
                return true;
            }
            if (operands.size() >= 2 && heap.divResults.count(operands[1])) {
                if (outErr) *outErr = "unsupported fractional Math.fround";
                return true;
            }
            outVal = opVals[1];
            return true;
        }
        if (method == "sqrt" && opVals.size() >= 2 && floatMode) {
            outVal = ctx.make_unary(BVOp::FSqrt, opVals[1], 64);
            return true;
        }
        if (heapTable.allowUfCalls() && opVals.size() >= 2) {
            if (method == "sin" || method == "cos" || method == "tan" ||
                method == "asin" || method == "acos" || method == "atan" ||
                method == "atan2" || method == "sinh" || method == "cosh" ||
                method == "tanh" || method == "asinh" || method == "acosh" ||
                method == "atanh" || method == "exp" || method == "expm1" ||
                method == "log" || method == "log1p" || method == "log10" ||
                method == "cbrt" || method == "hypot") {
                std::vector<BVNodeId> ufArgs;
                ufArgs.reserve(opVals.size() - 1);
                for (size_t i = 1; i < opVals.size(); ++i) ufArgs.push_back(opVals[i]);
                outVal = ctx.make_uf("Math." + method, ufArgs, 64);
                return true;
            }
        }
    }
    if (globalName == "Number" && opVals.size() >= 2) {
        if (floatMode) {
            BVNodeId a = opVals[1];
            if (method == "isNaN") {
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::FNe, a, a, 1));
                return true;
            }
            if (method == "isFinite") {
                BVNodeId posInf = makeF64ConstNode(ctx, std::numeric_limits<double>::infinity());
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::FLt, ctx.make_unary(BVOp::FAbs, a, 64), posInf, 1));
                return true;
            }
            if (method == "isInteger") {
                BVNodeId posInf = makeF64ConstNode(ctx, std::numeric_limits<double>::infinity());
                BVNodeId fin = ctx.make_binary(BVOp::FLt, ctx.make_unary(BVOp::FAbs, a, 64), posInf, 1);
                BVNodeId intEq = ctx.make_binary(BVOp::FEq, evalFloatFloorSymbolic(ctx, a), a, 1);
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::And, fin, intEq, 1));
                return true;
            }
        }
        if (method == "isFinite" || method == "isSafeInteger" || method == "isInteger") {
            outVal = one64;
            return true;
        }
        if (method == "isNaN") {
            outVal = zero64;
            return true;
        }
    }
    if (globalName == "String" &&
        (method == "fromCharCode" || method == "fromCodePoint") && opVals.size() >= 2) {
        BoundedSeq seq;
        seq.isString = true;
        size_t count = std::min<size_t>(opVals.size() - 1, kMaxBoundedSeqLen);
        seq.len = ctx.make_const(count, 64);
        std::vector<BVNodeId> chars;
        for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) {
            if (i < count) {
                BVNodeId ch = ctx.make_binary(BVOp::And, opVals[i + 1], ctx.make_const(0xFFFF, 64));
                seq.elems[i] = ch;
                chars.push_back(ch);
            } else {
                seq.elems[i] = zero64;
            }
        }
        heap.createLocalObject(heapTable, resultId);
        std::string p = heap.lookupObjPath(resultId);
        if (!p.empty()) {
            heap.stringPaths.insert(p);
            heap.writes[p + ".length"] = seq.len;
            for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) {
                heap.writes[p + "." + std::to_string(i)] = seq.elems[i];
            }
        }
        outVal = packBoundedStringNode(ctx, seq.len, seq.elems);
        if (outArrayLiteral) *outArrayLiteral = std::move(chars);
        return true;
    }
    if (globalName == "Object") {
        if (method == "is" && opVals.size() >= 3) {
            if (floatMode) {
                BVNodeId a = opVals[1], b = opVals[2];
                BVNodeId bothNan = ctx.make_binary(
                    BVOp::And, ctx.make_binary(BVOp::FNe, a, a, 1), ctx.make_binary(BVOp::FNe, b, b, 1), 1);
                BVNodeId sameBits = ctx.make_binary(BVOp::Eq, a, b, 1);
                outVal = makeFloatBool64(ctx, ctx.make_binary(BVOp::Or, bothNan, sameBits, 1));
            } else {
                outVal = ctx.make_zext(ctx.make_binary(BVOp::Eq, opVals[1], opVals[2], 1), 63);
            }
            return true;
        }
        if (method == "create") {
            outVal = heap.createLocalObject(heapTable, resultId);
            return true;
        }
    }
    return false;
}

bool SymbolicIlBuilder::tryEvalGlobalCall(const std::string& gName,
                                          const std::string& method,
                                          const il::Instruction& inst,
                                          SymState& state,
                                          std::string& outErr) {
    if (gName == "Array" && method == "isArray") {
        // An array the function made, or one it was given and uses as one,
        // is; a number, a boolean, undefined, null, a string or a function
        // is not. Of any other object it is not known.
        const il::ValueId a = inst.operands.empty() ? il::kNoValue : inst.operands.back();
        const std::string path = a == il::kNoValue ? std::string() : state.heap.resolveObjPath(state.heap.lookupObjPath(a));
        bool yes = false, no = a == il::kNoValue;
        if (!no && (isOpaqueResult(toBV64(getVal(state, a))) || capturedSite_.count(toBV64(getVal(state, a))))) {
            // A call's result, or a variable of the function that made this
            // one: the same answer for the same value.
            state.values[inst.result] = ctx_.make_ite(ctx_.make_uf("isArray", {toBV64(getVal(state, a))}, 1),
                                                      floatMode_ ? f64One_ : one64_, zero64_);
            setKind(state, inst.result, kindConst(kKindBool));
            return true;
        }
        if (!no) {
            if (state.arrayValues.count(a) || state.heap.arrayPaths.count(path) || heapTable_.isArrayRoot(path)) yes = true;
            else if (state.funcRefs.count(a) || state.heap.isStringValue(a) || heapTable_.isStringRoot(path) ||
                     (path.empty() && a != state.receiverId)) no = true;
        }
        if (!yes && !no) {
            // A value given to the function: the same answer for where it
            // came from.
            state.values[inst.result] = ctx_.make_ite(
                ctx_.make_uf("isArray", {ctx_.make_const(hashStringLiteral(path), 64)}, 1),
                floatMode_ ? f64One_ : one64_, zero64_);
            setKind(state, inst.result, kindConst(kKindBool));
            return true;
        }
        state.values[inst.result] = yes ? (floatMode_ ? f64One_ : one64_) : zero64_;
        setKind(state, inst.result, kindConst(kKindBool));
        return true;
    }
    const bool isMathCall = (gName == "Math") || (method.empty() && gName.rfind("Math.", 0) == 0);
    const size_t firstMathArgIdx = (gName == "Math") ? 1u : 2u;
    std::vector<BVNodeId> opVals;
    opVals.reserve(inst.operands.size());
    for (size_t idx = 0; idx < inst.operands.size(); ++idx) {
        const il::ValueId opId = inst.operands[idx];
        BVNodeId v = toBV64(getVal(state, opId));
        // ECMA-262 Math.* intrinsics apply ToNumber to every argument:
        // Number passes through unchanged; Bool -> 1.0/0.0; Null -> +0.0; Undefined -> NaN.
        if (isMathCall && floatMode_ && idx >= firstMathArgIdx) {
            auto kit = state.valueKind.find(opId);
            if (kit != state.valueKind.end()) {
                BVNodeId k = kit->second;
                const auto& kn = ctx_.nodes()[k];
                if (!(kn.op == BVOp::Const && kn.imm == kKindNumber)) {
                    BVNodeId isNum = ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNumber), 1);
                    BVNodeId isBool = ctx_.make_binary(BVOp::Eq, k, kindConst(kKindBool), 1);
                    BVNodeId isNull = ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNull), 1);
                    BVNodeId bTruth = ctx_.make_binary(
                        BVOp::And, ctx_.make_binary(BVOp::FEq, v, v, 1),
                        ctx_.make_binary(BVOp::FNe, v, zero64_, 1), 1);
                    BVNodeId boolNum = ctx_.make_ite(bTruth, f64One_, zero64_);
                    BVNodeId nanNum = makeF64ConstNode(ctx_, std::numeric_limits<double>::quiet_NaN());
                    BVNodeId coerced = ctx_.make_ite(isNull, zero64_, nanNum);
                    coerced = ctx_.make_ite(isBool, boolNum, coerced);
                    v = ctx_.make_ite(isNum, v, coerced);
                }
            } else if (state.undefValues.count(opId)) {
                v = makeF64ConstNode(ctx_, std::numeric_limits<double>::quiet_NaN());
            }
        }
        opVals.push_back(v);
    }
    BVNodeId gOut = zero64_;
    std::vector<BVNodeId> gArr;
    if (!evalGlobalMethodCallSymbolic(ctx_, heapTable_, state.heap, gName, method,
                                      inst.operands, opVals, inst.result, gOut, &gArr, &outErr)) {
        return false;
    }
    if (outErr.empty()) {
        state.values[inst.result] = gOut;
        if (!gArr.empty()) state.arrayValues[inst.result] = std::move(gArr);
        if (isMathCall) {
            setKind(state, inst.result, kindConst(kKindNumber));
            state.undefValues.erase(inst.result);
        }
        // The builtins whose result is a boolean, which the bit-vector alone
        // would leave a number.
        static const char* const kBoolBuiltins[] = {
            "isNaN", "isFinite", "Boolean", "Number.isNaN", "Number.isFinite", "Number.isInteger",
            "Number.isSafeInteger", "Object.is", "Array.isArray",
        };
        std::string full = method.empty() ? gName : gName + "." + method;
        for (const char* b : kBoolBuiltins) {
            if (full == b) setKind(state, inst.result, kindConst(kKindBool));
        }
    }
    return true;
}

// `global.get` / `name.resolve`: a global's value, or the identity token
// that member reads and calls on it are recognised by.
SymEvalOutcome SymbolicIlBuilder::evalGlobalGetOp(const il::Instruction& inst, SymState& state) {
    std::string gName;
    if (inst.keyIndex < mod_.keyConstants.size()) {
        gName = mod_.keyConstants[inst.keyIndex];
        state.globalRefs[inst.result] = gName;
    }
    if (gName == "undefined") {
        state.values[inst.result] = zero64_;
        state.undefValues.insert(inst.result);
        return {};
    }
    if (gName == "NaN") {
        if (floatMode_) {
            state.values[inst.result] = makeF64ConstNode(ctx_, std::numeric_limits<double>::quiet_NaN());
        } else {
            state.values[inst.result] = zero64_;
            state.undefValues.insert(inst.result);
        }
        return {};
    }
    if (gName == "Infinity") {
        if (!floatMode_) {
            if (inModuleInit_) { state.values[inst.result] = zero64_; return {}; }
            return {false, "Infinity constant requires float mode", false, zero64_, {}, {}, zero1_};
        }
        state.values[inst.result] = makeF64ConstNode(ctx_, std::numeric_limits<double>::infinity());
        return {};
    }
    std::string gPath = "__fn_" + (gName.empty() ? std::string("global") : gName);
    BVNodeId gTok = heapTable_.getObjectToken(gPath);
    for (size_t fi = 0; fi < mod_.functions.size(); ++fi) {
        const auto& cand = mod_.functions[fi];
        if (!cand.isExternal && !cand.isEntryPoint &&
            (cand.name == gName || cand.displayName == gName)) {
            uint32_t fIdx = static_cast<uint32_t>(fi);
            uint32_t capEnv = state.funcCapturedEnvs.count(fIdx) ? state.funcCapturedEnvs[fIdx] : 0;
            state.funcRefs[inst.result] = fIdx;
            state.funcEnvs[inst.result] = capEnv;
            gPath = "__fn_" + std::to_string(fi);
            gTok = ctx_.make_const(0x00F0000000000000ULL |
                                   (static_cast<uint64_t>(capEnv & 0xFFFFu) << 32) | fIdx, 64);
            break;
        }
    }
    state.heap.objPaths[inst.result] = gPath;
    state.values[inst.result] = gTok;
    if (state.funcRefs.count(inst.result)) return {};
    globalValueInWorld(state, inst.result, gName);
    // `foo` where the module set `globalThis.foo` (or such): what it set.
    for (const char* g : {"globalThis", "window", "self", "global"}) {
        const std::string base = std::string("__fn_") + g;
        if (gName.empty() || gName == g || !state.heap.writtenUnder(base, gName)) continue;
        const il::ValueId tmp = std::numeric_limits<il::ValueId>::max() - 1;
        state.heap.objPaths[tmp] = base;
        BVNodeId v = zero64_;
        bool undef = false;
        const bool ok = state.heap.evalPropGet(heapTable_, tmp, gName, inst.result, v, &undef);
        if (ok) {
            if (auto f = state.heap.propFuncRefs.find(base + "." + gName); f != state.heap.propFuncRefs.end()) {
                state.funcRefs[inst.result] = f->second;
                if (auto e = state.heap.propFuncEnvs.find(base + "." + gName); e != state.heap.propFuncEnvs.end())
                    state.funcEnvs[inst.result] = e->second;
            }
            state.values[inst.result] = v;
            state.valueKind.erase(inst.result);
            if (undef) state.undefValues.insert(inst.result);
            loadKind(state, tmp, gName, inst.result);
        }
        state.heap.objPaths.erase(tmp);
        if (!ok) {
            if (inModuleInit_) {
                initSkipped(state, "a read of a global the module set: " + gName);
                initGuessInto(state, inst.result);
                return {};
            }
            return {false, "a read of a global the module set: " + gName, false, zero64_, {}, {}, zero1_};
        }
        break;
    }
    return {};
}

void SymbolicIlBuilder::globalValueInWorld(SymState& state, il::ValueId result, const std::string& path) {
    // A global the module set a field of outside (setOutside), after a call
    // or set outside: what the host holds there then. (Other globals are the
    // host's, taken to stay as they are.)
    const BVNodeId w = state.heap.world;
    if (w == 0 || w == heapTable_.worldStart() || result == il::kNoValue) return;
    std::string where = path;
    for (const char* g : {"globalThis.", "window.", "self.", "global."}) {
        if (where.rfind(g, 0) == 0) where = where.substr(std::strlen(g));
    }
    const std::string first = where.substr(0, where.find('.'));
    if (first.empty() || !heapTable_.globalSetOutside(first)) return;
    state.values[result] = ctx_.make_uf("global:" + where, {w}, 64);
    state.valueKind[result] = ctx_.make_uf("globalkind:" + where, {w}, kKindWidth);
}

}  // namespace bronze::check
