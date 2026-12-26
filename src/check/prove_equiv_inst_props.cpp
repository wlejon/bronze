#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {

il::Type ilValueStaticType(const il::Function& fn, il::ValueId id) {
    if (id == il::kNoValue) return il::Type::Void;
    if (id < fn.params.size()) return fn.params[id].type;
    for (const auto& blk : fn.blocks) {
        for (const auto& p : blk.params) {
            if (p.id == id) return p.type;
        }
        for (const auto& ins : blk.instructions) {
            if (ins.result == id) return ins.type;
        }
    }
    return il::Type::Void;
}

}  // namespace

SymbolicIlBuilder::InstStep SymbolicIlBuilder::evalPropOrConstInst(const il::Function& fn,
                                                                   const il::Instruction& inst,
                                                                   SymState& state,
                                                                   uint32_t inlineDepth,
                                                                   SymEvalOutcome& out) {
    (void)inlineDepth;
    using Op = il::Op;
    switch (inst.op) {
                case Op::ConstI32:
                    state.values[inst.result] = floatMode_
                        ? makeF64ConstNode(ctx_, static_cast<double>(inst.immI32))
                        : ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(inst.immI32)), 64);
                    break;
                case Op::ConstF64: {
                    if (floatMode_) {
                        state.values[inst.result] = makeF64ConstNode(ctx_, inst.immF64);
                        break;
                    }
                    if (std::isnan(inst.immF64) || std::isinf(inst.immF64) || std::trunc(inst.immF64) != inst.immF64) {
                        if (inModuleInit_) {
                            // Each version's own guess: as doubles it is the
                            // number (compareIlFunctionPairRoots retries so).
                            heapTable_.noteInitNeedsFloat();
                            state.values[inst.result] = initGuess(inst.result);
                            break;
                        }
                        { out = {false, std::isnan(inst.immF64) || std::isinf(inst.immF64)                                           ? "non-finite floating-point constant"
                                           : "fractional floating-point constant", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    state.values[inst.result] = ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(inst.immF64)), 64);
                    break;
                }
                case Op::ConstBool:
                    state.values[inst.result] = (inst.immI32 != 0) ? (floatMode_ ? f64One_ : one64_) : zero64_;
                    break;
                case Op::ConstNull:
                case Op::ConstUndefined:
                    state.values[inst.result] = zero64_;
                    state.undefValues.insert(inst.result);
                    setKind(state, inst.result, kindConst(inst.op == Op::ConstNull ? kKindNull : kKindNullish));
                    break;
                case Op::IsNullish: {
                    const BVNodeId n = inst.operands.empty() ? zero1_ : nullishKind(effKind(state, inst.operands[0]));
                    state.values[inst.result] = n == zero1_ ? zero64_
                                              : n == one1_  ? (floatMode_ ? f64One_ : one64_)
                                                            : ctx_.make_ite(n, floatMode_ ? f64One_ : one64_, zero64_);
                    break;
                }
                case Op::ToInt32:
                    state.values[inst.result] = toSInt32In64(inst.operands.empty() ? zero64_ : getVal(state, inst.operands[0]));
                    setKind(state, inst.result, kindConst(kKindNumber));
                    break;
                case Op::UnboxF64:
                case Op::I32ToF64: {
                    if (!floatMode_ && inst.op == Op::I32ToF64 && !inst.operands.empty()) {   // the same integer
                        state.values[inst.result] = toSInt32In64(getVal(state, inst.operands[0]));
                        setKind(state, inst.result, kindConst(kKindNumber));
                        break;
                    }
                    if (!floatMode_ || inst.operands.empty()) {
                        out = {false, "unbox.f64 requires floatMode", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    const il::Type opTy = ilValueStaticType(fn, inst.operands[0]);
                    const BVNodeId k = effKind(state, inst.operands[0]);
                    const auto& kn = ctx_.nodes()[k];
                    if (!(kn.op == BVOp::Const && kn.imm == kKindNumber)) {
                        out = {false, "unbox.f64/i32.to.f64 requires known-Number operand", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    if (inst.op == Op::UnboxF64 && opTy != il::Type::Dynamic) {
                        out = {false, "unbox.f64 requires Dynamic operand type", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    if (inst.op == Op::I32ToF64 && opTy != il::Type::I32) {
                        out = {false, "i32.to.f64 requires I32 operand type", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    state.values[inst.result] = toBV64(getVal(state, inst.operands[0]));
                    setKind(state, inst.result, kindConst(kKindNumber));
                    state.undefValues.erase(inst.result);
                    break;
                }
                case Op::UnboxI32: {
                    if (inst.operands.empty()) {
                        out = {false, "unbox.i32 missing operand", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    const il::Type opTy = ilValueStaticType(fn, inst.operands[0]);
                    if (opTy != il::Type::Dynamic && opTy != il::Type::F64) {
                        out = {false, "unbox.i32 requires Dynamic or F64 operand type", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    const BVNodeId k = effKind(state, inst.operands[0]);
                    const auto& kn = ctx_.nodes()[k];
                    if (!(kn.op == BVOp::Const && kn.imm == kKindNumber)) {
                        out = {false, "unbox.i32 requires known-Number operand", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    if (floatMode_) {
                        // Matches il2mir: trunc.i32(fptosi.i64(x)) — distinct from JS ToInt32
                        // for out-of-range doubles so unsound ToInt32->UnboxI32 rewrites are caught.
                        BVNodeId a = toBV64(getVal(state, inst.operands[0]));
                        BVNodeId i64v = ctx_.make_unary(BVOp::FpToSi, a, 64);
                        BVNodeId i32v = ctx_.make_extract(i64v, 31, 0);
                        state.values[inst.result] = ctx_.make_unary(BVOp::SiToFp, i32v, 64);
                    } else {
                        state.values[inst.result] = toSInt32In64(getVal(state, inst.operands[0]));
                    }
                    setKind(state, inst.result, kindConst(kKindNumber));
                    state.undefValues.erase(inst.result);
                    break;
                }
                case Op::MathFn: {
                    const auto intr = static_cast<il::Intrinsic>(inst.immI32);
                    const bool isBinary = (intr == il::Intrinsic::MathMin || intr == il::Intrinsic::MathMax ||
                                           intr == il::Intrinsic::MathImul);
                    const size_t wantOps = isBinary ? 2u : 1u;
                    if (inst.operands.size() != wantOps) {
                        out = {false, "math.* intrinsic arity mismatch", false, zero64_, {}, {}, zero1_};
                        return InstStep::Return;
                    }
                    auto isKnownNumOp = [&](size_t idx) -> bool {
                        const BVNodeId k = effKind(state, inst.operands[idx]);
                        const auto& kn = ctx_.nodes()[k];
                        return kn.op == BVOp::Const && kn.imm == kKindNumber;
                    };
                    const bool isIntMath =
                        (intr == il::Intrinsic::MathImul || intr == il::Intrinsic::MathClz32) ||
                        ((intr == il::Intrinsic::MathMin || intr == il::Intrinsic::MathMax) &&
                         inst.type == il::Type::I32);
                    const bool isFloatMath =
                        (intr == il::Intrinsic::MathAbs || intr == il::Intrinsic::MathFloor ||
                         intr == il::Intrinsic::MathCeil || intr == il::Intrinsic::MathTrunc ||
                         intr == il::Intrinsic::MathRound || intr == il::Intrinsic::MathSign ||
                         intr == il::Intrinsic::MathFround ||
                         ((intr == il::Intrinsic::MathMin || intr == il::Intrinsic::MathMax) &&
                          inst.type != il::Type::I32));
                    if (isIntMath) {
                        if (inst.type != il::Type::I32) {
                            out = {false, "i32 math.* intrinsic requires I32 result type", false, zero64_, {}, {}, zero1_};
                            return InstStep::Return;
                        }
                        for (size_t idx = 0; idx < wantOps; ++idx) {
                            if (ilValueStaticType(fn, inst.operands[idx]) != il::Type::I32 || !isKnownNumOp(idx)) {
                                out = {false, "i32 math.* intrinsic requires I32 known-Number operands", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                        }
                    } else if (isFloatMath) {
                        if (inst.type != il::Type::F64) {
                            out = {false, "f64 math.* intrinsic requires F64 result type", false, zero64_, {}, {}, zero1_};
                            return InstStep::Return;
                        }
                        for (size_t idx = 0; idx < wantOps; ++idx) {
                            const il::Type ty = ilValueStaticType(fn, inst.operands[idx]);
                            if ((ty != il::Type::F64 && ty != il::Type::I32) || !isKnownNumOp(idx)) {
                                out = {false, "f64 math.* intrinsic requires F64/I32 known-Number operands", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                        }
                    }
                    BVNodeId a = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId b = isBinary ? toBV64(getVal(state, inst.operands[1])) : zero64_;
                    BVNodeId nan64 = floatMode_ ? makeF64ConstNode(ctx_, std::numeric_limits<double>::quiet_NaN()) : zero64_;
                    switch (intr) {
                        case il::Intrinsic::MathAbs:
                            state.values[inst.result] = floatMode_
                                ? ctx_.make_unary(BVOp::FAbs, a, 64)
                                : ctx_.make_ite(ctx_.make_binary(BVOp::Slt, a, zero64_, 1),
                                                ctx_.make_unary(BVOp::Neg, a, 64), a);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathFloor:
                            if (!floatMode_) {
                                out = {false, "math.floor requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            state.values[inst.result] = ctx_.make_unary(BVOp::FFloor, a, 64);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathCeil:
                            if (!floatMode_) {
                                out = {false, "math.ceil requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            state.values[inst.result] = ctx_.make_unary(BVOp::FCeil, a, 64);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathTrunc:
                            if (!floatMode_) {
                                out = {false, "math.trunc requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            state.values[inst.result] = evalFloatTruncSymbolic(ctx_, a);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathRound:
                            if (!floatMode_) {
                                out = {false, "math.round requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            state.values[inst.result] = evalFloatRoundSymbolic(ctx_, a);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathSign:
                            if (!floatMode_) {
                                out = {false, "math.sign requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            state.values[inst.result] = ctx_.make_ite(
                                ctx_.make_binary(BVOp::FNe, a, a, 1), a,
                                ctx_.make_ite(ctx_.make_binary(BVOp::FEq, a, zero64_, 1), a,
                                              ctx_.make_ite(ctx_.make_binary(BVOp::FLt, a, zero64_, 1),
                                                            makeF64ConstNode(ctx_, -1.0),
                                                            makeF64ConstNode(ctx_, 1.0))));
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathFround:
                            if (!floatMode_) {
                                out = {false, "math.fround requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            state.values[inst.result] =
                                ctx_.make_unary(BVOp::FpExt, ctx_.make_unary(BVOp::FpTrunc, a, 32), 64);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        case il::Intrinsic::MathClz32: {
                            BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a) : ctx_.make_extract(a, 31, 0);
                            BVNodeId clz32 = ctx_.make_unary(BVOp::Clz, a32, 32);
                            state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, clz32, 64)
                                                                   : ctx_.make_zext(clz32, 32);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        }
                        case il::Intrinsic::MathMin:
                        case il::Intrinsic::MathMax: {
                            const bool isMin = (intr == il::Intrinsic::MathMin);
                            if (inst.type == il::Type::I32) {
                                BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a) : ctx_.make_extract(a, 31, 0);
                                BVNodeId b32 = floatMode_ ? evalFloatToInt32Node(ctx_, b) : ctx_.make_extract(b, 31, 0);
                                BVNodeId pick = ctx_.make_binary(isMin ? BVOp::Slt : BVOp::Sgt, a32, b32, 1);
                                BVNodeId r32 = ctx_.make_ite(pick, a32, b32);
                                state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r32, 64)
                                                                       : ctx_.make_sext(r32, 32);
                            } else {
                                if (!floatMode_) {
                                    out = {false, "math.min/max f64 requires floatMode", false, zero64_, {}, {}, zero1_};
                                    return InstStep::Return;
                                }
                                BVNodeId anyNan = ctx_.make_binary(
                                    BVOp::Or, ctx_.make_binary(BVOp::FNe, a, a, 1),
                                    ctx_.make_binary(BVOp::FNe, b, b, 1), 1);
                                BVNodeId ord = ctx_.make_binary(isMin ? BVOp::FMin : BVOp::FMax, a, b, 64);
                                state.values[inst.result] = ctx_.make_ite(anyNan, nan64, ord);
                            }
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        }
                        case il::Intrinsic::MathImul: {
                            BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a) : ctx_.make_extract(a, 31, 0);
                            BVNodeId b32 = floatMode_ ? evalFloatToInt32Node(ctx_, b) : ctx_.make_extract(b, 31, 0);
                            BVNodeId prod32 = ctx_.make_binary(BVOp::Mul, a32, b32, 32);
                            state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, prod32, 64)
                                                                   : ctx_.make_sext(prod32, 32);
                            setKind(state, inst.result, kindConst(kKindNumber));
                            break;
                        }
                        case il::Intrinsic::NumberIsFinite:
                        case il::Intrinsic::GlobalIsFinite: {
                            if (!floatMode_) {
                                out = {false, "math.isFinite requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            const BVNodeId k = effKind(state, inst.operands[0]);
                            const auto& kn = ctx_.nodes()[k];
                            if (intr == il::Intrinsic::GlobalIsFinite &&
                                !(kn.op == BVOp::Const && kn.imm == kKindNumber)) {
                                out = {false, "global isFinite requires known-Number operand", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            BVNodeId posInf = makeF64ConstNode(ctx_, std::numeric_limits<double>::infinity());
                            BVNodeId isFin = ctx_.make_binary(BVOp::FLt, ctx_.make_unary(BVOp::FAbs, a, 64), posInf, 1);
                            if (intr == il::Intrinsic::NumberIsFinite) {
                                BVNodeId isNum = ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNumber), 1);
                                isFin = ctx_.make_binary(BVOp::And, isNum, isFin, 1);
                            }
                            state.values[inst.result] = ctx_.make_ite(isFin, f64One_, zero64_);
                            setKind(state, inst.result, kindConst(kKindBool));
                            break;
                        }
                        case il::Intrinsic::NumberIsNaN:
                        case il::Intrinsic::GlobalIsNaN: {
                            if (!floatMode_) {
                                out = {false, "math.isNaN requires floatMode", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            const BVNodeId k = effKind(state, inst.operands[0]);
                            const auto& kn = ctx_.nodes()[k];
                            if (intr == il::Intrinsic::GlobalIsNaN &&
                                !(kn.op == BVOp::Const && kn.imm == kKindNumber)) {
                                out = {false, "global isNaN requires known-Number operand", false, zero64_, {}, {}, zero1_};
                                return InstStep::Return;
                            }
                            BVNodeId isNan = ctx_.make_binary(BVOp::FNe, a, a, 1);
                            if (intr == il::Intrinsic::NumberIsNaN) {
                                BVNodeId isNum = ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNumber), 1);
                                isNan = ctx_.make_binary(BVOp::And, isNum, isNan, 1);
                            }
                            state.values[inst.result] = ctx_.make_ite(isNan, f64One_, zero64_);
                            setKind(state, inst.result, kindConst(kKindBool));
                            break;
                        }
                        default:
                            out = {false, "unsupported math.* intrinsic in symbolic IL evaluator", false, zero64_, {}, {}, zero1_};
                            return InstStep::Return;
                    }
                    state.undefValues.erase(inst.result);
                    break;
                }
                case Op::NumTruthy:
                    state.values[inst.result] = toBV64(toBool1(inst.operands.empty() ? zero64_ : getVal(state, inst.operands[0])));
                    break;
                case Op::Box:
                case Op::Unbox:
                case Op::ToNumeric:
                case Op::ToStr: {
                    if (inst.op == Op::ToStr && heapTable_.numericParams() && !inst.operands.empty() &&
                        !state.heap.isStringValue(inst.operands[0])) {
                        { out = {false, kNumberToStringReason, false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    if (!inst.operands.empty()) {
                        il::ValueId src = inst.operands[0];
                        state.values[inst.result] = toBV64(getVal(state, src));
                        state.heap.propagateAlias(src, inst.result);
                        if (state.arrayValues.count(src)) state.arrayValues[inst.result] = state.arrayValues[src];
                        if (state.funcRefs.count(src)) state.funcRefs[inst.result] = state.funcRefs[src];
                        if (state.funcEnvs.count(src)) state.funcEnvs[inst.result] = state.funcEnvs[src];
                        if (state.ctorOf.count(src)) state.ctorOf[inst.result] = state.ctorOf[src];
                        if (state.globalRefs.count(src)) state.globalRefs[inst.result] = state.globalRefs[src];
                        if (state.envIds.count(src)) state.envIds[inst.result] = state.envIds[src];
                        if (state.undefValues.count(src)) state.undefValues.insert(inst.result);
                        if (inst.op != Op::ToNumeric && state.hashedStrings.count(src)) {
                            state.hashedStrings.insert(inst.result);
                        }
                        if (inst.op == Op::Box) setKind(state, inst.result, kindOf(state, src));
                        // To a boolean: undefined and null are false, whatever
                        // bits a parameter that may be one holds.
                        if (inst.op == Op::Unbox && inst.type == il::Type::Bool) {
                            const BVNodeId n = nullishKind(kindOf(state, src));
                            if (n != zero1_ && n != one1_) {
                                state.values[inst.result] =
                                    ctx_.make_ite(n, zero64_, toBV64(toBool1(state.values[inst.result])));
                            }
                        }
                    } else if (inst.op == Op::Box && inst.keyIndex < mod_.keyConstants.size()) {
                        evalBoxStringLiteral(mod_.keyConstants[inst.keyIndex], inst.result, state);
                    } else {
                        state.values[inst.result] = zero64_;
                    }
                    break;
                }
                case Op::TypeOf:
                case Op::TypeOfIs: {
                    // `typeof a` only compared with strings: each comparison
                    // is the `typeof.is` test of that string (so a switch on
                    // it is the tests an if chain makes).
                    if (inst.op == Op::TypeOf && !inst.operands.empty() && typeofOnlyCompared(fn, inst.result)) {
                        state.typeofOf[inst.result] = inst.operands[0];
                        state.values[inst.result] = zero64_;
                        break;
                    }
                    if (std::string why = evalTypeOfInst(fn, inst, state, inlineDepth); !why.empty()) {
                        { out = {false, std::move(why), false, zero64_, {}, {}, zero1_, zero1_}; return InstStep::Return; }
                    }
                    break;
                }
                case Op::IsObject: {
                    // The receiver is an object (a method is called on one;
                    // a primitive receiver is not modelled), as is an object
                    // the function allocated. Anything else is not known.
                    const il::ValueId op0 = inst.operands.empty() ? il::kNoValue : inst.operands[0];
                    const bool isRecv = op0 != il::kNoValue && op0 == state.receiverId;
                    const bool isLocal = op0 != il::kNoValue && state.heap.lookupObjPath(op0).rfind("__local_", 0) == 0;
                    if (!isRecv && !isLocal) {
                        { out = {false, "unsupported IL operation: is.object", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    state.values[inst.result] = one64_;
                    break;
                }
                case Op::GetNewTarget:
                    if (state.isConstructCall) {
                        state.values[inst.result] = one64_;
                    } else {
                        state.values[inst.result] = zero64_;
                        state.undefValues.insert(inst.result);
                    }
                    break;
                case Op::InstanceOf: {
                    if (inst.operands.size() >= 2) {
                        uint32_t rhsFn = UINT32_MAX;
                        if (state.funcRefs.count(inst.operands[1])) {
                            rhsFn = state.funcRefs[inst.operands[1]];
                        } else {
                            BVNodeId rv = toBV64(getVal(state, inst.operands[1]));
                            if (rv < ctx_.nodes().size() && ctx_.nodes()[rv].op == BVOp::Const &&
                                (ctx_.nodes()[rv].imm >> 48) == 0x00F0u) {
                                rhsFn = static_cast<uint32_t>(ctx_.nodes()[rv].imm & 0xFFFFFFFFu);
                            }
                        }
                        if (rhsFn != UINT32_MAX) {
                            il::ValueId lhsId = inst.operands[0];
                            if (state.ctorOf.count(lhsId)) {
                                bool match = (state.ctorOf[lhsId] == rhsFn);
                                state.values[inst.result] = match ? (floatMode_ ? f64One_ : one64_) : zero64_;
                                break;
                            }
                            if (state.arrayValues.count(lhsId) || state.heap.isStringValue(lhsId) ||
                                state.undefValues.count(lhsId) ||
                                (state.isConstructCall && state.heap.lookupObjPath(lhsId).rfind("__local_", 0) != 0)) {
                                state.values[inst.result] = zero64_;
                                break;
                            }
                        }
                    }
                    if (inModuleInit_) {
                        state.values[inst.result] = initGuess(inst.result);
                        break;
                    }
                    if (heapTable_.opaqueCalls() && inst.operands.size() >= 2) {
                        evalInstanceOfUnknown(inst, state);
                        break;
                    }
                    { out = {false, "unsupported IL operation: instanceof on unknown object", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                }
                case Op::IsPlainArray:
                    // Fixed when the value is made, and not known of one the
                    // function was given: either answer, the same each time.
                    if (!inst.operands.empty() && !state.arrayValues.count(inst.operands[0])) {
                        const BVNodeId v = toBV64(getVal(state, inst.operands[0]));
                        state.values[inst.result] = toBV64(ctx_.make_uf("isArray", {v}, 1));
                        break;
                    }
                    state.values[inst.result] = one64_;
                    break;
                case Op::IsNumber:
                case Op::IsDenseArray:
                case Op::IsTypedArray:
                    if (inst.result != il::kNoValue) state.values[inst.result] = one64_;
                    break;
                case Op::ClassExtend:
                    if (!inModuleInit_ && (inst.operands.size() < 2 ||
                        (!state.funcRefs.count(inst.operands[1]) && !state.globalRefs.count(inst.operands[1])))) {
                        { out = {false, "unsupported IL operation: class.extend", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    break;
                case Op::KeepAlive:
                case Op::EnvInitTdz:
                    break;
                case Op::CreateObject:
                    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
                    break;
                case Op::CreateFunction:
                case Op::FunctionRef: {
                    uint32_t capEnv = (inst.op == Op::CreateFunction && !inst.operands.empty() &&
                                       state.envIds.count(inst.operands[0]))
                                          ? state.envIds[inst.operands[0]] : 0;
                    state.funcRefs[inst.result] = inst.calleeIndex;
                    state.funcEnvs[inst.result] = capEnv;
                    state.funcCapturedEnvs[inst.calleeIndex] = capEnv;
                    std::string fnPath = "__fn_" + std::to_string(inst.calleeIndex);
                    state.heap.objPaths[inst.result] = fnPath;
                    uint64_t fnTok = 0x00F0000000000000ULL |
                                     (static_cast<uint64_t>(capEnv & 0xFFFFu) << 32) |
                                     static_cast<uint64_t>(inst.calleeIndex);
                    state.values[inst.result] = ctx_.make_const(fnTok, 64);
                    break;
                }
                case Op::MethodDef: {
                    if (inst.operands.size() >= 2 && inst.keyIndex < mod_.keyConstants.size()) {
                        std::string rPath = state.heap.lookupObjPath(inst.operands[0]);
                        if (!rPath.empty() && state.funcRefs.count(inst.operands[1])) {
                            uint32_t mFn = state.funcRefs[inst.operands[1]];
                            std::string fullKey = rPath + "." + mod_.keyConstants[inst.keyIndex];
                            state.heap.propFuncRefs[fullKey] = mFn;
                            if (state.funcEnvs.count(inst.operands[1])) {
                                state.heap.propFuncEnvs[fullKey] = state.funcEnvs[inst.operands[1]];
                            }
                            if (state.protoToCtor.count(rPath)) {
                                state.funcOwnerCtor[mFn] = state.protoToCtor[rPath];
                            }
                        }
                    }
                    break;
                }
                case Op::PropGet: {
                    if (inst.operands.empty() || inst.keyIndex >= mod_.keyConstants.size()) {
                        { out = {false, "malformed PropGet", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    const std::string& key = mod_.keyConstants[inst.keyIndex];
                    if (key == "constructor" && state.ctorOf.count(inst.operands[0])) {
                        uint32_t cIdx = state.ctorOf[inst.operands[0]];
                        uint32_t capEnv = state.funcCapturedEnvs.count(cIdx) ? state.funcCapturedEnvs[cIdx] : 0;
                        state.funcRefs[inst.result] = cIdx;
                        state.funcEnvs[inst.result] = capEnv;
                        std::string fnPath = "__fn_" + std::to_string(cIdx);
                        state.heap.objPaths[inst.result] = fnPath;
                        uint64_t fnTok = 0x00F0000000000000ULL |
                                         (static_cast<uint64_t>(capEnv & 0xFFFFu) << 32) |
                                         static_cast<uint64_t>(cIdx);
                        state.values[inst.result] = ctx_.make_const(fnTok, 64);
                        break;
                    }
                    auto gIt = state.globalRefs.find(inst.operands[0]);
                    // A field of a global the module set (or under it): read
                    // as any object's.
                    if (gIt != state.globalRefs.end()) {
                        std::string gp = state.heap.lookupObjPath(inst.operands[0]);
                        if (!gp.empty() && state.heap.writtenUnder(state.heap.resolveObjPath(gp), key)) {
                            gIt = state.globalRefs.end();
                        }
                    }
                    if (gIt != state.globalRefs.end()) {
                        BVNodeId gVal = zero64_;
                        bool isMethodRef = false;
                        std::string gErr;
                        if (!tryEvalGlobalPropGetSymbolic(ctx_, gIt->second, key, floatMode_, gVal, isMethodRef, &gErr)) {
                            { out = {false, gErr, false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                        }
                        if (isMethodRef) {
                            const std::string gPath = gIt->second + "." + key;
                            state.globalRefs[inst.result] = gPath;
                            // What the host holds there: the same in both
                            // versions, but no value known (`globalThis.n > 9`
                            // was read as 1 > 9).
                            state.values[inst.result] =
                                floatMode_ ? ctx_.make_uf("host:" + gPath, {}, 64)
                                           : ctx_.make_sext(ctx_.make_uf("host:" + gPath, {}, 32), 32);
                            state.valueKind[inst.result] = ctx_.make_uf("hostkind:" + gPath, {}, kKindWidth);
                            globalValueInWorld(state, inst.result, gPath);
                        } else {
                            state.values[inst.result] = gVal;
                        }
                        break;
                    }
                    std::string rPath = state.heap.lookupObjPath(inst.operands[0]);
                    auto arrIt = state.arrayValues.find(inst.operands[0]);
                    if (arrIt != state.arrayValues.end() && key == "length" &&
                        (rPath.empty() || !state.heap.writes.count(rPath + ".length"))) {
                        state.values[inst.result] = ctx_.make_const(arrIt->second.size(), 64);
                        break;
                    }
                    if (!rPath.empty() && state.heap.propFuncRefs.count(rPath + "." + key)) {
                        state.funcRefs[inst.result] = state.heap.propFuncRefs[rPath + "." + key];
                        if (state.heap.propFuncEnvs.count(rPath + "." + key)) {
                            state.funcEnvs[inst.result] = state.heap.propFuncEnvs[rPath + "." + key];
                        }
                    } else if (state.ctorOf.count(inst.operands[0])) {
                        uint32_t cIdx = state.ctorOf[inst.operands[0]];
                        if (state.ctorToProto.count(cIdx)) {
                            std::string pPath = state.ctorToProto[cIdx] + "." + key;
                            if (state.heap.propFuncRefs.count(pPath)) {
                                state.funcRefs[inst.result] = state.heap.propFuncRefs[pPath];
                                if (state.heap.propFuncEnvs.count(pPath)) {
                                    state.funcEnvs[inst.result] = state.heap.propFuncEnvs[pPath];
                                }
                            }
                        }
                    }
                    if (std::string why = capturedReadRefusal(state, inst.operands[0]); !why.empty()) {
                        { out = {false, std::move(why), false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    BVNodeId propVal = zero64_;
                    bool isUndefProp = false;
                    if (!state.heap.evalPropGet(heapTable_, inst.operands[0], key, inst.result, propVal, &isUndefProp)) {
                        if (inModuleInit_) {
                            initSkipped(state, "unsupported PropGet on non-tracked receiver: ." + key);
                            initGuessInto(state, inst.result);
                            break;
                        }
                        // A field of what a call outside may have left in a
                        // field (`host.g(); b.species.share`): an object the
                        // host can reach, of no known type, so its read (a
                        // getter may run) is a call outside given it, as one
                        // of a call's result is.
                        if (leftByCall(getVal(state, inst.operands[0]))) {
                            const std::string opKey = std::string(il::opName(inst.op)) + " ." + key;
                            SymState probe = state;
                            const SymEvalOutcome got = evalOpaqueCall(inst, "(" + opKey + ")", opKey, il::kNoValue,
                                                                      inst.operands, probe, "", false, true);
                            if (got.supported) {
                                state = std::move(probe);
                                break;
                            }
                        }
                        { out = {false,                                "unsupported PropGet on non-tracked receiver: ." + key +
                                    (inlineDepth > 0 && !fn.name.empty() ? " (in " + fn.name + ")" : std::string()),
                                false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    // A function's own prototype, where nothing set it: an
                    // object of that function's (`A.prototype` is not
                    // `B.prototype`, nor undefined).
                    bool ownPrototype = false;
                    if (key == "prototype" && state.funcRefs.count(inst.operands[0])) {
                        uint32_t cIdx = state.funcRefs[inst.operands[0]];
                        std::string pPath = state.heap.lookupObjPath(inst.result);
                        if (!pPath.empty()) {
                            state.protoToCtor[pPath] = cIdx;
                            state.ctorToProto[cIdx] = pPath;
                            state.heap.propFuncRefs[pPath + ".constructor"] = cIdx;
                            state.moduleCtorIdx = cIdx;
                            if (isUndefProp && !state.heap.writes.count(pPath)) {
                                propVal = heapTable_.getObjectToken(pPath);
                                isUndefProp = false;
                                ownPrototype = true;
                            }
                        }
                    }
                    if (propVal < ctx_.nodes().size() && ctx_.nodes()[propVal].op == BVOp::Const &&
                        (ctx_.nodes()[propVal].imm >> 48) == 0x00F0u) {
                        state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[propVal].imm & 0xFFFFFFFFu);
                        state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[propVal].imm >> 32) & 0xFFFFu);
                    }
                    if (isUndefProp) state.undefValues.insert(inst.result);
                    state.values[inst.result] = propVal;
                    loadKind(state, inst.operands[0], key, inst.result);
                    if (ownPrototype) setKind(state, inst.result, kindConst(kKindNumber));
                    if (const BVNodeId rk = effKind(state, inst.operands[0]); rk != kindConst(kKindNumber)) {
                        // A field of undefined or null: it throws.
                        if (const BVNodeId n = nullishKind(rk); n != zero1_) noteThrow(state, n, state.heap);
                    }
                    break;
                }
                case Op::PropSet:
                case Op::DefineOwnAttr: {
                    if (inst.operands.size() < 2 || inst.keyIndex >= mod_.keyConstants.size()) {
                        { out = {false, "malformed PropSet", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    const std::string& key = mod_.keyConstants[inst.keyIndex];
                    BVNodeId valNode = toBV64(getVal(state, inst.operands[1]));
                    std::string rPath = state.heap.lookupObjPath(inst.operands[0]);
                    if (isCapturedPath(state, rPath)) {
                        { out = {false, "a field of an object a variable of the function that made this one holds is set",                                false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    if (!rPath.empty() && state.funcRefs.count(inst.operands[1])) {
                        uint32_t mFn = state.funcRefs[inst.operands[1]];
                        state.heap.propFuncRefs[rPath + "." + key] = mFn;
                        if (state.funcEnvs.count(inst.operands[1])) {
                            state.heap.propFuncEnvs[rPath + "." + key] = state.funcEnvs[inst.operands[1]];
                        }
                        if (key == "constructor") {
                            state.protoToCtor[rPath] = mFn;
                            state.ctorToProto[mFn] = rPath;
                            state.moduleCtorIdx = mFn;
                        } else if (state.protoToCtor.count(rPath)) {
                            state.funcOwnerCtor[mFn] = state.protoToCtor[rPath];
                        }
                    }
                    if (key == "prototype" && state.funcRefs.count(inst.operands[0])) {
                        uint32_t cIdx = state.funcRefs[inst.operands[0]];
                        std::string vPath = state.heap.lookupObjPath(inst.operands[1]);
                        if (!vPath.empty()) {
                            state.protoToCtor[vPath] = cIdx;
                            state.ctorToProto[cIdx] = vPath;
                            state.heap.propFuncRefs[vPath + ".constructor"] = cIdx;
                            state.moduleCtorIdx = cIdx;
                            std::string pref = vPath + ".";
                            for (const auto& [pk, mFn] : state.heap.propFuncRefs) {
                                if (pk.rfind(pref, 0) == 0 && pk != vPath + ".constructor") {
                                    state.funcOwnerCtor[mFn] = cIdx;
                                }
                            }
                        }
                    }
                    auto arrIt = state.arrayValues.find(inst.operands[1]);
                    if (!rPath.empty() && arrIt != state.arrayValues.end()) {
                        state.heap.writes[rPath + "." + key + ".length"] =
                            ctx_.make_const(arrIt->second.size(), 64);
                        for (size_t idx = 0; idx < arrIt->second.size(); ++idx) {
                            state.heap.writes[rPath + "." + key + "." + std::to_string(idx)] =
                                arrIt->second[idx];
                        }
                    }
                    if (!state.heap.evalPropSet(heapTable_, inst.operands[0], key, valNode, inst.operands[1])) {
                        if (auto g = state.globalRefs.find(inst.operands[0]);
                            g != state.globalRefs.end() && setOutside(inst, g->second, key, {inst.operands[1]}, state)) {
                            break;
                        }
                        if (inModuleInit_) {
                            initSkipped(state, "unsupported PropSet on non-tracked receiver: ." + key);
                            break;
                        }
                        { out = {false, "unsupported PropSet on non-tracked receiver", false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    storeKind(state, inst.operands[0], key, inst.operands[1]);
                    if (key == "length") state.arrayValues.erase(inst.operands[0]);
                    if (inst.result != il::kNoValue) state.values[inst.result] = valNode;
                    break;
                }
                case Op::ConcatBegin:
                case Op::ConcatAppend:
                    if (heapTable_.numericParams() &&
                        std::any_of(inst.operands.begin(), inst.operands.end(),
                                    [&](il::ValueId v) { return !state.heap.isStringValue(v); })) {
                        { out = {false, kNumberConcatReason, false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    if (inst.op == Op::ConcatAppend) {
                        if (inst.operands.size() >= 2) {
                            evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                        }
                    } else if (inst.operands.empty()) {
                        evalBoxStringLiteral("", inst.result, state);
                    } else if (inst.operands.size() == 1) {
                        state.values[inst.result] = toBV64(getVal(state, inst.operands[0]));
                        state.heap.propagateAlias(inst.operands[0], inst.result);
                        if (state.hashedStrings.count(inst.operands[0])) state.hashedStrings.insert(inst.result);
                    } else {
                        evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                    }
                    break;
                case Op::ConcatN:
                    if (heapTable_.numericParams() &&
                        std::any_of(inst.operands.begin(), inst.operands.end(),
                                    [&](il::ValueId v) { return !state.heap.isStringValue(v); })) {
                        { out = {false, kNumberConcatReason, false, zero64_, {}, {}, zero1_}; return InstStep::Return; }
                    }
                    // Folded left to right into the result, which each step
                    // reads before it writes.
                    evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                    for (size_t k = 2; k < inst.operands.size(); ++k) {
                        evalStringConcatOp(inst.result, inst.operands[k], inst.result, state);
                    }
                    break;
                case Op::ConcatEnd:
                    if (!inst.operands.empty()) {
                        state.values[inst.result] = toBV64(getVal(state, inst.operands[0]));
                        state.heap.propagateAlias(inst.operands[0], inst.result);
                        if (state.hashedStrings.count(inst.operands[0])) state.hashedStrings.insert(inst.result);
                    }
                    break;
        default:
            return InstStep::NotHandled;
    }
    return InstStep::Continue;
}

}  // namespace bronze::check
