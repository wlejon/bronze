#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {
// Whether a UF named `name` is under `root`.
bool coneHasUf(const BVContext& ctx, BVNodeId root, std::string_view name) {
    if (root == 0 || root >= ctx.nodes().size()) return false;
    std::vector<BVNodeId> cone;
    std::vector<uint32_t> vars;
    ctx.compute_cone(root, cone, vars);
    for (BVNodeId id : cone) {
        const auto& n = ctx.nodes()[id];
        if (n.op == BVOp::UF && ctx.uf_symbol_name(n.imm) == name) return true;
    }
    return false;
}
}  // namespace

SymEvalOutcome SymbolicIlBuilder::evalBlockPath(const il::Function& fn,
                                                il::BlockId blockId,
                                                SymState state,
                                                uint32_t steps,
                                                uint32_t inlineDepth,
                                                il::BlockId stopAtBlock,
                                                SymState* outStopState) {
    const uint32_t maxSteps = inModuleInit_ ? kMaxModuleInitSteps : kMaxBlockSteps;
    const uint32_t maxVisits = inModuleInit_ ? kMaxModuleInitVisits : kMaxTotalBlockVisits;
    // Each path that branches is followed in a call of its own: how deep
    // those nest is bounded (the stack is).
    struct NestGuard {
        uint32_t& d;
        explicit NestGuard(uint32_t& n) : d(n) { ++d; }
        ~NestGuard() { --d; }
    } nest(pathNesting_);
    if (pathNesting_ > kMaxPathNesting) {
        if (inModuleInit_) {
            moduleInitPartial_ = true;
            if (moduleInitStop_.empty()) moduleInitStop_ = "its nesting limit";
            initHalted_ = true;
            saveModuleInitSnapshot(state);
            return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
        }
        return {false, "symbolic path limit exceeded", false, zero64_, {}, {}, zero1_, zero1_};
    }
    std::vector<uint8_t> blockInCycle;
    const uint32_t rawLoopBound = inModuleInit_ ? 64u : computeFunctionSymbolicLoopBound(fn, blockInCycle);
    const uint32_t symLoopBound = (inlineDepth > 0 && !inModuleInit_) ? std::min(rawLoopBound, 2u) : rawLoopBound;
    auto checkBackedgeLimit = [&](il::BlockId srcBlk, il::BlockId dstBlk, SymState& st) -> bool {
        if (dstBlk > srcBlk) return true;
        for (auto& [bId, cnt] : st.loopHeaderVisits) {
            if (bId > dstBlk) cnt = 0;
        }
        uint32_t visits = ++st.loopHeaderVisits[dstBlk];
        if (inModuleInit_) return true;
        uint32_t limit = st.symbolicLoopActive ? symLoopBound : 64u;
        if (visits > limit) {
            hitLoopUnrollBound_ = true;
            if (maxLoopBoundUsed_ == 0 || limit < maxLoopBoundUsed_) maxLoopBoundUsed_ = limit;
            return false;
        }
        return true;
    };
    while (true) {
        if (stopAtBlock != il::kNoBlock && blockId == stopAtBlock) {
            if (outStopState) *outStopState = std::move(state);
            return {true, {}, true, zero64_, {}, {}, zero1_, zero1_};
        }
        if (++totalVisits_ > maxVisits) {
            if (inModuleInit_) {
                moduleInitPartial_ = true;
                if (moduleInitStop_.empty()) moduleInitStop_ = "its path limit";
                initHalted_ = true;
                saveModuleInitSnapshot(state);
                return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
            }
            return {false, "symbolic path limit exceeded", false, zero64_, {}, {}, zero1_, zero1_};
        }
        if (steps > maxSteps) {
            if (inModuleInit_) {
                moduleInitPartial_ = true;
                if (moduleInitStop_.empty()) moduleInitStop_ = "its step limit";
                initHalted_ = true;
                saveModuleInitSnapshot(state);
                return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
            }
            hitLoopUnrollBound_ = true;
            if (maxLoopBoundUsed_ == 0 || symLoopBound < maxLoopBoundUsed_) maxLoopBoundUsed_ = symLoopBound;
            return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
        }
        if (blockId >= fn.blocks.size()) {
            return {false, "invalid block target", false, zero64_, {}, {}, zero1_};
        }

        bool jumpedInPlace = false;
        const il::Block& blk = fn.blocks[blockId];
        for (size_t instIdx = 0; instIdx < blk.instructions.size(); ++instIdx) {
            const auto& inst = blk.instructions[instIdx];
            using Op = il::Op;
            if (inst.op == Op::TypeOf && inst.result != il::kNoValue) {
                // Lowering leaves the `typeof` a `typeof x === 'T'` was
                // fused from: unused, it is nothing.
                bool used = false;
                for (const auto& b : fn.blocks) {
                    for (const auto& i2 : b.instructions) {
                        for (il::ValueId u : i2.operands) used = used || u == inst.result;
                        for (il::ValueId u : i2.target.args) used = used || u == inst.result;
                        for (il::ValueId u : i2.elseTarget.args) used = used || u == inst.result;
                    }
                }
                if (!used) {
                    state.values[inst.result] = zero64_;
                    continue;
                }
            }
            if (inst.op == Op::StringInternProbe && inst.operands.size() == 1 && state.typeofOf.count(inst.operands[0])) {
                state.typeofOf[inst.result] = state.typeofOf[inst.operands[0]];
                state.values[inst.result] = zero64_;
                continue;
            }
            noteUndefUses(inst, state);
            if ((!initChangedNames_.empty() || !initFrozen_.empty()) && touchesInitChanged(state, inst)) {
                // An object init changed in a way not followed: in init, a
                // read of it is this version's own and a set of it skipped;
                // after, not decided.
                if (!inModuleInit_) {
                    return {false, "an object module init changed with Object.defineProperty (or such) is read or set",
                            false, zero64_, {}, {}, zero1_, zero1_};
                }
                if (inst.op != Op::PropGet && inst.op != Op::ElemGet && inst.op != Op::In &&
                    inst.op != Op::ForInKeys && inst.op != Op::ObjectRest) {
                    initSkipped(state, "a set or call of an object it changed with Object.defineProperty (or such)");
                }
                initGuessInto(state, inst.result);
                continue;
            }
            if (evalOnOpaque(inst, state)) continue;
            if (std::string why = opaqueUseRefusal(inst, state); !why.empty()) {
                // An operation on a value from outside whose type is not
                // known (`r[k]`, `r + 1`, `x instanceof R`): what it does
                // depends on that value (a getter, valueOf, a proxy may run),
                // so it is a call outside given its operands, named for it.
                bool asCall = false;
                switch (inst.op) {
                    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
                    case Op::ConcatAppend: case Op::ElemGet: case Op::ElemSet: case Op::PropGet:
                    case Op::PropSet: case Op::InstanceOf: case Op::In: {
                        std::string opKey = il::opName(inst.op);
                        if (inst.op == Op::PropGet || inst.op == Op::PropSet) {
                            if (inst.keyIndex >= mod_.keyConstants.size()) break;
                            opKey += " ." + mod_.keyConstants[inst.keyIndex];
                        }
                        SymState probe = state;
                        const SymEvalOutcome out = evalOpaqueCall(inst, "(" + opKey + ")", opKey, il::kNoValue,
                                                                  inst.operands, probe, why, false, true);
                        if (out.supported) {
                            state = std::move(probe);
                            if (inst.op == Op::ElemSet && !inst.operands.empty())
                                state.arrayValues.erase(inst.operands[0]);
                            asCall = true;
                        }
                        break;
                    }
                    default:
                        break;
                }
                if (asCall) continue;
                // In init: what it makes is this version's own, and what it
                // may do (a getter, a set) is skipped.
                if (inModuleInit_ && (inst.result != il::kNoValue || inst.op == Op::PropSet ||
                                      inst.op == Op::ElemSet || inst.op == Op::PropDelete ||
                                      inst.op == Op::ElemDelete)) {
                    initSkipped(state, why);
                    initGuessInto(state, inst.result);
                    continue;
                }
                return {false, std::move(why), false, zero64_, {}, {}, zero1_, zero1_};
            }
            {
                SymEvalOutcome stepOut;
                InstStep step = evalPropOrConstInst(fn, inst, state, inlineDepth, stepOut);
                if (step == InstStep::Return) return stepOut;
                if (step == InstStep::NotHandled) {
                    step = evalElemEnvOrCallInst(fn, inst, state, inlineDepth, stepOut);
                    if (step == InstStep::Return) return stepOut;
                }
                if (step == InstStep::Continue) {
                    if (inst.result != il::kNoValue && inst.type == il::Type::Bool) {
                        setKind(state, inst.result, kindConst(kKindBool));
                    }
                    continue;
                }
            }
            switch (inst.op) {
                case Op::NumericStep:
                    state.values[inst.result] = floatMode_
                        ? ctx_.make_binary(BVOp::FAdd, toBV64(getVal(state, inst.operands[0])),
                                           makeF64ConstNode(ctx_, static_cast<double>(inst.immI32)), 64)
                        : ctx_.make_binary(BVOp::Add, toBV64(getVal(state, inst.operands[0])),
                                           ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(inst.immI32)), 64));
                    break;
                case Op::Add:
                case Op::Sub:
                case Op::Mul: {
                    auto isStr = [&](il::ValueId v) {
                        return state.heap.isStringValue(v) || state.hashedStrings.count(v) > 0;
                    };
                    if (inst.op == Op::Add && inst.operands.size() >= 2 &&
                        (isStr(inst.operands[0]) || isStr(inst.operands[1]))) {
                        if (heapTable_.numericParams() && !(isStr(inst.operands[0]) && isStr(inst.operands[1]))) {
                            return {false, kNumberConcatReason, false, zero64_, {}, {}, zero1_};
                        }
                        evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                        break;
                    }
                    BVNodeId lhs = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId rhs = toBV64(getVal(state, inst.operands[1]));
                    if (floatMode_) {
                        BVNodeId fOut = zero64_;
                        evalFloatBinaryOpSymbolic(ctx_, inst.op, lhs, rhs, fOut);
                        state.values[inst.result] = fOut;
                        break;
                    }
                    BVOp bvOp = (inst.op == Op::Add) ? BVOp::Add : (inst.op == Op::Sub ? BVOp::Sub : BVOp::Mul);
                    auto lIv = getSignedInterval64(ctx_, lhs, heapTable_.domainMin(), heapTable_.domainMax(), 16, &state.heap.refinedIntervals);
                    auto rIv = getSignedInterval64(ctx_, rhs, heapTable_.domainMin(), heapTable_.domainMax(), 16, &state.heap.refinedIntervals);
                    if (bvOp == BVOp::Mul) {
                        auto maxAbs = [](int64_t lo, int64_t hi) -> uint64_t {
                            uint64_t aLo = (lo == INT64_MIN) ? (1ULL << 63) : static_cast<uint64_t>(std::abs(lo));
                            uint64_t aHi = (hi == INT64_MIN) ? (1ULL << 63) : static_cast<uint64_t>(std::abs(hi));
                            return std::max(aLo, aHi);
                        };
                        uint64_t maxAbsL = maxAbs(lIv.smin, lIv.smax);
                        uint64_t maxAbsR = maxAbs(rIv.smin, rIv.smax);
                        if (maxAbsR > 0 && maxAbsL > (1ULL << 62) / maxAbsR) {
                            if (inModuleInit_) {
                            // Each version's own guess: as doubles it is the
                            // number (compareIlFunctionPairRoots retries so).
                            heapTable_.noteInitNeedsFloat();
                            state.values[inst.result] = initGuess(inst.result);
                            break;
                        }
                            return {false, "integer multiplication can exceed 2^53 safe integer range", false, zero64_, {}, {}, zero1_};
                        }
                        BVNodeId prod = ctx_.make_binary(BVOp::Mul, lhs, rhs);
                        if (maxAbsR > 0 && maxAbsL > (1ULL << 53) / maxAbsR) {
                            prod = roundSignedInt64AsDouble(ctx_, prod);
                        }
                        state.values[inst.result] = prod;
                        break;
                    }
                    static constexpr int64_t kMaxSafeAddOperand = (1LL << 52);
                    if (lIv.smin < -kMaxSafeAddOperand || lIv.smax > kMaxSafeAddOperand ||
                        rIv.smin < -kMaxSafeAddOperand || rIv.smax > kMaxSafeAddOperand) {
                        if (inModuleInit_) {
                            // Each version's own guess: as doubles it is the
                            // number (compareIlFunctionPairRoots retries so).
                            heapTable_.noteInitNeedsFloat();
                            state.values[inst.result] = initGuess(inst.result);
                            break;
                        }
                        return {false, "integer addition/subtraction can exceed 2^53 safe integer range", false, zero64_, {}, {}, zero1_};
                    }
                    if (bvOp == BVOp::Add) {
                        const auto& ln = ctx_.nodes()[lhs];
                        const auto& rn = ctx_.nodes()[rhs];
                        if (ln.op == BVOp::SExt && rn.op == BVOp::SExt) {
                            const auto& lc = ctx_.nodes()[ln.a];
                            const auto& rc = ctx_.nodes()[rn.a];
                            bool andOr = (lc.op == BVOp::And && rc.op == BVOp::Or) ||
                                         (lc.op == BVOp::Or && rc.op == BVOp::And);
                            if (andOr && ((lc.a == rc.a && lc.b == rc.b) || (lc.a == rc.b && lc.b == rc.a))) {
                                BVNodeId u = lc.a;
                                BVNodeId v = lc.b;
                                uint32_t extBits = 64 - lc.width;
                                lhs = ctx_.make_sext(u, extBits);
                                rhs = ctx_.make_sext(v, extBits);
                            }
                        }
                    }
                    if (inst.operands.size() >= 2 && bvOp == BVOp::Add) {
                        if (state.heap.divResults.count(inst.operands[1])) {
                            const auto& d = state.heap.divResults[inst.operands[1]];
                            BVNodeId off = (d.intOffset != 0) ? ctx_.make_binary(BVOp::Add, lhs, d.intOffset) : lhs;
                            state.heap.divResults[inst.result] = {d.num, d.den, off};
                        } else if (state.heap.divResults.count(inst.operands[0])) {
                            const auto& d = state.heap.divResults[inst.operands[0]];
                            BVNodeId off = (d.intOffset != 0) ? ctx_.make_binary(BVOp::Add, d.intOffset, rhs) : rhs;
                            state.heap.divResults[inst.result] = {d.num, d.den, off};
                        }
                    }
                    state.values[inst.result] = ctx_.make_binary(bvOp, lhs, rhs);
                    break;
                }
                case Op::Pow: {
                    bool ok = false;
                    BVNodeId lhs = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId rhs = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId r = floatMode_ ? evalFloatPowSymbolic(ctx_, lhs, rhs, ok)
                                            : evalPowSymbolic(ctx_, lhs, rhs, ok,
                                                              heapTable_.domainMin(), heapTable_.domainMax());
                    if (!ok) return {false, "unsupported symbolic exponentiation", false, zero64_, {}, {}, zero1_};
                    state.values[inst.result] = r;
                    break;
                }
                case Op::Div:
                case Op::Mod: {
                    BVNodeId divVal = zero64_;
                    std::string divErr;
                    BVNodeId lhs = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId rhs = toBV64(getVal(state, inst.operands[1]));
                    if (floatMode_) {
                        if (!evalFloatBinaryOpSymbolic(ctx_, inst.op, lhs, rhs, divVal, &divErr)) {
                            return {false, divErr, false, zero64_, {}, {}, zero1_};
                        }
                    } else if (!evalDivOrModSymbolic(ctx_, mod_, fn, blk, instIdx, lhs, rhs, state.heap, divVal, &divErr,
                                                     heapTable_.domainMin(), heapTable_.domainMax())) {
                        return {false, divErr, false, zero64_, {}, {}, zero1_};
                    }
                    state.values[inst.result] = divVal;
                    break;
                }
                case Op::Neg:
                    state.values[inst.result] = ctx_.make_unary(
                        floatMode_ ? BVOp::FNeg : BVOp::Neg, toBV64(getVal(state, inst.operands[0])), 64);
                    break;
                case Op::BitAnd:
                case Op::BitOr:
                case Op::BitXor: {
                    BVNodeId a64 = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId b64 = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a64) : ctx_.make_extract(a64, 31, 0);
                    BVNodeId b32 = floatMode_ ? evalFloatToInt32Node(ctx_, b64) : ctx_.make_extract(b64, 31, 0);
                    BVOp bvOp = (inst.op == Op::BitAnd) ? BVOp::And
                                : (inst.op == Op::BitOr)  ? BVOp::Or : BVOp::Xor;
                    BVNodeId r32 = ctx_.make_binary(bvOp, a32, b32);
                    state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r32, 64) : ctx_.make_sext(r32, 32);
                    break;
                }
                case Op::BitNot: {
                    BVNodeId a64 = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a64) : ctx_.make_extract(a64, 31, 0);
                    BVNodeId r32 = ctx_.make_unary(BVOp::Not, a32);
                    state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r32, 64) : ctx_.make_sext(r32, 32);
                    break;
                }
                case Op::Shl:
                case Op::Shr:
                case Op::UShr: {
                    BVNodeId a64 = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId b64 = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a64) : ctx_.make_extract(a64, 31, 0);
                    BVNodeId b32 = floatMode_ ? evalFloatToInt32Node(ctx_, b64) : ctx_.make_extract(b64, 31, 0);
                    BVNodeId sh32 = ctx_.make_binary(BVOp::And, b32, ctx_.make_const(31, 32));
                    BVOp shOp = (inst.op == Op::Shl) ? BVOp::Shl
                                                     : (inst.op == Op::Shr ? BVOp::AShr : BVOp::LShr);
                    BVNodeId r32 = ctx_.make_binary(shOp, a32, sh32);
                    if (floatMode_) {
                        state.values[inst.result] = (inst.op == Op::UShr)
                            ? ctx_.make_unary(BVOp::SiToFp, ctx_.make_zext(r32, 32), 64)
                            : ctx_.make_unary(BVOp::SiToFp, r32, 64);
                    } else {
                        state.values[inst.result] = (inst.op == Op::UShr) ? ctx_.make_zext(r32, 32) : ctx_.make_sext(r32, 32);
                    }
                    break;
                }
                case Op::CmpEq:
                case Op::StrictEq:
                case Op::LooseEq:
                case Op::CmpNe: {
                    bool isEq = (inst.op != Op::CmpNe);
                    BVNodeId tVal = floatMode_ ? f64One_ : one64_;
                    // `typeof a` compared with a string: typeof.is of it.
                    if (inst.operands.size() == 2 &&
                        (state.typeofOf.count(inst.operands[0]) || state.typeofOf.count(inst.operands[1]))) {
                        const bool lhs = state.typeofOf.count(inst.operands[0]) > 0;
                        const il::ValueId of = state.typeofOf[inst.operands[lhs ? 0 : 1]];
                        const std::string* lit = stringLiteralOf(fn, inst.operands[lhs ? 1 : 0]);
                        static const char* const kNames[] = {"undefined", "object", "boolean", "number",
                                                             "string", "symbol", "bigint", "function"};
                        int32_t tagIdx = -1;
                        for (int32_t t = 0; lit && t < il::kTypeOfNone; ++t) {
                            if (*lit == kNames[t]) tagIdx = t;
                        }
                        if (tagIdx < 0) {   // no typeof is that string
                            state.values[inst.result] = isEq ? zero64_ : tVal;
                            break;
                        }
                        il::Instruction is = inst;
                        is.op = Op::TypeOfIs;
                        is.operands = {of};
                        is.immI32 = tagIdx;
                        if (std::string why = evalTypeOfInst(fn, is, state, inlineDepth); !why.empty()) {
                            return {false, std::move(why), false, zero64_, {}, {}, zero1_, zero1_};
                        }
                        if (!isEq) {
                            state.values[inst.result] = ctx_.make_ite(toBool1(state.values[inst.result]), zero64_, tVal);
                        }
                        break;
                    }
                    // A value given to the function (a parameter, a field of
                    // one) compared with a string: it may be that string.
                    // Which string it is is one unknown of where it came
                    // from, so it is one string at most (`t === 'a' || t ===
                    // 'b'` is not `t === 'a'`) and the same at every read.
                    // `==` with a string converts (`5 == '5'`, `0 == ''`, an
                    // object's toString): one unknown test of the value (or
                    // where it came from) and the string, the same in both.
                    if (inst.op == Op::LooseEq && inst.operands.size() == 2) {
                        const bool litL = stringLiteralOf(fn, inst.operands[0]) != nullptr;
                        const std::string* lit = stringLiteralOf(fn, inst.operands[litL ? 0 : 1]);
                        const il::ValueId other = inst.operands[litL ? 1 : 0];
                        if (lit && !stringLiteralOf(fn, other) && !state.heap.isStringValue(other)) {
                            const BVNodeId litC = ctx_.make_const(hashStringLiteral(*lit), 64);
                            const BVNodeId where = givenValueSite(fn, state, other, inlineDepth);
                            const BVNodeId hit = where != 0
                                ? ctx_.make_uf("looseeq:str", {where, litC}, 1)
                                : ctx_.make_uf("looseeq:str", {toBV64(getVal(state, other)), effKind(state, other), litC}, 1);
                            state.values[inst.result] = ctx_.make_ite(
                                isEq ? hit : ctx_.make_binary(BVOp::Xor, hit, one1_, 1), tVal, zero64_);
                            break;
                        }
                    }
                    if (inst.operands.size() == 2) {
                        const bool litL = stringLiteralOf(fn, inst.operands[0]) != nullptr;
                        const std::string* lit = stringLiteralOf(fn, inst.operands[litL ? 0 : 1]);
                        const il::ValueId other = inst.operands[litL ? 1 : 0];
                        if (lit && !stringLiteralOf(fn, other)) {
                            if (const BVNodeId where = givenValueSite(fn, state, other, inlineDepth); where != 0) {
                                const BVNodeId k = effKind(state, other);
                                BVNodeId hit = ctx_.make_binary(
                                    BVOp::And, ctx_.make_uf("isstr", {where}, 1),
                                    ctx_.make_binary(BVOp::Eq, ctx_.make_uf("strid", {where}, 64),
                                                     ctx_.make_const(hashStringLiteral(*lit), 64), 1), 1);
                                if (k != kindConst(kKindNumber)) {
                                    hit = ctx_.make_binary(BVOp::And, hit,
                                                           ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNumber), 1), 1);
                                }
                                state.values[inst.result] = ctx_.make_ite(
                                    isEq ? hit : ctx_.make_binary(BVOp::Xor, hit, one1_, 1), tVal, zero64_);
                                break;
                            }
                        }
                    }
                    // Over kinds: undefined and null are equal to each
                    // other only under `==`, and `===` also tells a boolean
                    // from the number it is held as.
                    const BVNodeId k0 = effKind(state, inst.operands[0]), k1 = effKind(state, inst.operands[1]);
                    const BVNodeId n0 = nullishKind(k0), n1 = nullishKind(k1);
                    BVNodeId a = toBV64(getVal(state, inst.operands[0])), b = toBV64(getVal(state, inst.operands[1]));
                    const BVNodeId sameVal = ctx_.make_binary(floatMode_ ? BVOp::FEq : BVOp::Eq, a, b, 1);
                    // Kinds known here are folded, so a comparison of two
                    // numbers is the bare value test the solvers recognise.
                    auto constKind = [&](BVNodeId k) {
                        for (uint64_t c = 0; c < 4; ++c)
                            if (k == kindConst(c)) return static_cast<int>(c);
                        return -1;
                    };
                    const int c0 = constKind(k0), c1 = constKind(k1);
                    BVNodeId eq1;
                    if (c0 >= 0 && c1 >= 0) {
                        const bool nul0 = c0 >= static_cast<int>(kKindNullish), nul1 = c1 >= static_cast<int>(kKindNullish);
                        if (inst.op == Op::LooseEq) eq1 = (nul0 && nul1) ? one1_ : (nul0 || nul1) ? zero1_ : sameVal;
                        else eq1 = c0 != c1 ? zero1_ : nul0 ? one1_ : sameVal;
                    } else if (inst.op == Op::LooseEq) {
                        eq1 = ctx_.make_binary(BVOp::Or, ctx_.make_binary(BVOp::And, n0, n1, 1),
                                               ctx_.make_binary(BVOp::And, ctx_.make_binary(BVOp::Xor, ctx_.make_binary(BVOp::Or, n0, n1, 1), one1_, 1),
                                                                sameVal, 1), 1);
                    } else {
                        eq1 = ctx_.make_binary(BVOp::And, ctx_.make_binary(BVOp::Eq, k0, k1, 1),
                                               ctx_.make_binary(BVOp::Or, n0, sameVal, 1), 1);
                    }
                    if (eq1 == sameVal) {
                        const BVOp cmpOp = floatMode_ ? (isEq ? BVOp::FEq : BVOp::FNe) : (isEq ? BVOp::Eq : BVOp::Ne);
                        state.values[inst.result] = toBV64(ctx_.make_binary(cmpOp, a, b, 1));
                    } else {
                        state.values[inst.result] = ctx_.make_ite(isEq ? eq1 : ctx_.make_binary(BVOp::Xor, eq1, one1_, 1), tVal, zero64_);
                    }
                    state.heap.recordObjComparison(inst.result, inst.operands[0], inst.operands[1], isEq);
                    {
                        const std::string lp = state.heap.lookupObjPath(inst.operands[0]);
                        const std::string rp = state.heap.lookupObjPath(inst.operands[1]);
                        if (!lp.empty() && !rp.empty() && lp != rp) heapTable_.noteCompared(lp, rp);
                    }
                    break;
                }
                case Op::CmpLt: case Op::RelLt: case Op::CmpLe: case Op::RelLe:
                case Op::CmpGt: case Op::RelGt: case Op::CmpGe: case Op::RelGe: {
                    BVNodeId a = toBV64(getVal(state, inst.operands[0])), b = toBV64(getVal(state, inst.operands[1]));
                    bool swapOps = (inst.op == Op::CmpGt || inst.op == Op::RelGt || inst.op == Op::CmpGe || inst.op == Op::RelGe);
                    bool isLe = (inst.op == Op::CmpLe || inst.op == Op::RelLe || inst.op == Op::CmpGe || inst.op == Op::RelGe);
                    BVOp cmpOp = floatMode_ ? (isLe ? BVOp::FLe : BVOp::FLt) : (isLe ? BVOp::Sle : BVOp::Slt);
                    state.values[inst.result] = toBV64(ctx_.make_binary(cmpOp, swapOps ? b : a, swapOps ? a : b, 1));
                    break;
                }
                case Op::InBounds: {
                    if (floatMode_) return {false, "a bounds test over floats", false, zero64_, {}, {}, zero1_, zero1_};
                    // (uint32)index < (uint32)length (il_op.h).
                    BVNodeId i = ctx_.make_zext(ctx_.make_extract(toBV64(getVal(state, inst.operands[0])), 31, 0), 32);
                    BVNodeId n = ctx_.make_zext(ctx_.make_extract(toBV64(getVal(state, inst.operands[1])), 31, 0), 32);
                    if (inst.immI32 != 0) return {false, "a widened bounds test", false, zero64_, {}, {}, zero1_, zero1_};
                    state.values[inst.result] = toBV64(ctx_.make_binary(BVOp::Slt, i, n, 1));
                    break;
                }
                case Op::Throw:
                    if (inlineDepth == 0 && !inModuleInit_) exposeClosureScopes(state, 0, 0);
                    return {true, {}, true, zero64_, leftHeap(state), {}, one1_, zero1_};
                case Op::Jump:
                    if (!checkBackedgeLimit(blockId, inst.target.block, state)) {
                        return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                    }
                    applyEdgeArgsInPlace(fn, inst.target, state);
                    blockId = inst.target.block;
                    ++steps;
                    jumpedInPlace = true;
                    break;
                case Op::Branch: {
                    BVNodeId condNode = toBool1(toBV64(getVal(state, inst.operands[0])));
                    int folded = tryFoldRefinedBranchCond(ctx_, condNode, heapTable_.domainMin(),
                                                          heapTable_.domainMax(), state.heap.refinedIntervals);
                    if (folded >= 0) {
                        const il::BlockTarget& edge = (folded != 0) ? inst.target : inst.elseTarget;
                        if (!checkBackedgeLimit(blockId, edge.block, state)) {
                            return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                        }
                        applyEdgeArgsInPlace(fn, edge, state);
                        blockId = edge.block;
                        ++steps;
                        jumpedInPlace = true;
                        break;
                    }
                    if (blockId < blockInCycle.size() && blockInCycle[blockId]) {
                        state.symbolicLoopActive = true;
                    }
                    if (inModuleInit_) {
                        // A loop init goes round again on a test it cannot
                        // decide: each time round forks, with no end it knows.
                        bool again = false;
                        for (const auto& [h, cnt] : state.loopHeaderVisits) again = again || cnt >= 2;
                        // Nor one on what it guessed: either way is a guess,
                        // and following both costs what it cannot pay back.
                        if (!again && initGuesses_ > 0) {
                            again = coneHasUf(ctx_, condNode, initTag_ + "guess") ||
                                    coneHasUf(ctx_, condNode, initTag_ + "guesskind");
                        }
                        if (again) {
                            moduleInitPartial_ = true;
                            if (moduleInitStop_.empty()) moduleInitStop_ = "a loop on a test it cannot decide";
                            initHalted_ = true;
                            saveModuleInitSnapshot(state);
                            return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
                        }
                    }
                    il::BlockId mergedJoin = il::kNoBlock;
                    if (tryMergeLocalDiamond(fn, blockId, inst, condNode, steps, inlineDepth, state, mergedJoin)) {
                        blockId = mergedJoin;
                        ++steps;
                        jumpedInPlace = true;
                        break;
                    }
                    SymState trueState = state;
                    if (trackUndefUse_) {
                        trueState.pathCond = conj(state.pathCond, condNode);
                        state.pathCond = conj(state.pathCond, ctx_.make_binary(BVOp::Xor, condNode, one1_, 1));
                    }
                    trueState.heap.unifyBranchAlias(heapTable_, inst.operands[0], condNode, true);
                    applyEdgeArgsInPlace(fn, inst.target, trueState);
                    SymEvalOutcome trueOut;
                    if (!checkBackedgeLimit(blockId, inst.target.block, trueState)) {
                        trueOut = {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                    } else {
                        trueOut = evalBlockPath(fn, inst.target.block, std::move(trueState), steps + 1, inlineDepth);
                    }
                    if (!trueOut.supported) return trueOut;

                    state.heap.unifyBranchAlias(heapTable_, inst.operands[0], condNode, false);
                    applyEdgeArgsInPlace(fn, inst.elseTarget, state);
                    SymEvalOutcome falseOut;
                    if (!checkBackedgeLimit(blockId, inst.elseTarget.block, state)) {
                        falseOut = {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                    } else {
                        falseOut = evalBlockPath(fn, inst.elseTarget.block, std::move(state), steps + 1, inlineDepth);
                    }
                    if (!falseOut.supported) return falseOut;

                    BVNodeId tExc = (trueOut.exceededBoundNode != 0) ? trueOut.exceededBoundNode : zero1_;
                    BVNodeId fExc = (falseOut.exceededBoundNode != 0) ? falseOut.exceededBoundNode : zero1_;
                    if (trueOut.hasReturn && falseOut.hasReturn) {
                        BVNodeId tThrew = (trueOut.threwNode != 0) ? trueOut.threwNode : zero1_;
                        BVNodeId fThrew = (falseOut.threwNode != 0) ? falseOut.threwNode : zero1_;
                        BVNodeId merged = (tThrew == one1_ && fThrew != one1_) ? falseOut.returnVal
                                        : (fThrew == one1_ && tThrew != one1_) ? trueOut.returnVal
                                        : ctx_.make_ite(condNode, trueOut.returnVal, falseOut.returnVal);
                        BVNodeId mergedThrew = (tThrew == fThrew) ? tThrew : ctx_.make_ite(condNode, tThrew, fThrew);
                        BVNodeId mergedExc = (tExc == fExc) ? tExc : ctx_.make_ite(condNode, tExc, fExc);
                        SymbolicHeapState mergedHeap = SymbolicHeapState::mergeBranches(
                            heapTable_, condNode, trueOut.finalHeap, falseOut.finalHeap,
                            trueOut.returnVal, tThrew, falseOut.returnVal, fThrew, merged);
                        std::string retObj = (trueOut.returnObjPath == falseOut.returnObjPath) ? trueOut.returnObjPath
                                           : (tThrew == one1_ && fThrew != one1_) ? falseOut.returnObjPath
                                           : (fThrew == one1_ && tThrew != one1_) ? trueOut.returnObjPath : std::string{};
                        uint32_t retCtor = (trueOut.returnCtorOf == falseOut.returnCtorOf) ? trueOut.returnCtorOf
                                         : (tThrew == one1_ && fThrew != one1_) ? falseOut.returnCtorOf
                                         : (fThrew == one1_ && tThrew != one1_) ? trueOut.returnCtorOf : UINT32_MAX;
                        BVNodeId tKind = returnKindOf(trueOut);
                        BVNodeId fKind = returnKindOf(falseOut);
                        BVNodeId mergedKind = (tThrew == one1_ && fThrew != one1_) ? fKind
                                            : (fThrew == one1_ && tThrew != one1_) ? tKind
                                            : mergeKinds(condNode, tKind, fKind);
                        return {true, {}, true, merged, std::move(mergedHeap), std::move(retObj), mergedThrew, mergedExc,
                                UINT32_MAX, 0, retCtor, {}, {}, mergedKind};
                    }
                    if (trueOut.hasReturn) {
                        trueOut.exceededBoundNode = ctx_.make_binary(BVOp::Or, ctx_.make_unary(BVOp::Not, condNode), tExc);
                        return trueOut;
                    }
                    if (falseOut.hasReturn) {
                        falseOut.exceededBoundNode = ctx_.make_binary(BVOp::Or, condNode, fExc);
                        return falseOut;
                    }
                    return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                }
                case Op::Ret: {
                    if (inModuleInit_) saveModuleInitSnapshot(state);
                    BVNodeId ret = inst.operands.empty() ? zero64_ : toBV64(getVal(state, inst.operands[0]));
                    std::string retPath = inst.operands.empty() ? std::string{} : state.heap.lookupObjPath(inst.operands[0]);
                    uint32_t retFnRef = (!inst.operands.empty() && state.funcRefs.count(inst.operands[0]))
                                            ? state.funcRefs[inst.operands[0]] : UINT32_MAX;
                    uint32_t retFnEnv = (!inst.operands.empty() && state.funcEnvs.count(inst.operands[0]))
                                            ? state.funcEnvs[inst.operands[0]] : 0;
                    uint32_t retCtor = (!inst.operands.empty() && state.ctorOf.count(inst.operands[0]))
                                           ? state.ctorOf[inst.operands[0]] : UINT32_MAX;
                    std::string retGlob = (!inst.operands.empty() && state.globalRefs.count(inst.operands[0]))
                                              ? state.globalRefs[inst.operands[0]] : std::string{};
                    std::vector<BVNodeId> retArr = (!inst.operands.empty() && state.arrayValues.count(inst.operands[0]))
                                                       ? state.arrayValues[inst.operands[0]] : std::vector<BVNodeId>{};
                    if (inlineDepth == 0 && !inModuleInit_ && !inst.operands.empty()) {
                        canonicalizeSeqReturn(inst.operands[0], state, retPath, ret);
                    }
                    if (inlineDepth == 0 && !inModuleInit_) exposeClosureScopes(state, ret, retFnEnv);
                    BVNodeId pathThrew = (state.threwCond != 0) ? state.threwCond : zero1_;
                    BVNodeId pathExc = (state.exceededCond != 0) ? state.exceededCond : zero1_;
                    BVNodeId retKind = inst.operands.empty() ? kindConst(kKindNullish) : effKind(state, inst.operands[0]);
                    if (ret < ctx_.nodes().size() && ctx_.nodes()[ret].op == BVOp::UF && isOpaqueResult(ret)) {
                        // A call's result read back from where it was stored keeps its type.
                        const std::string sym(ctx_.uf_symbol_name(ctx_.nodes()[ret].imm));
                        const std::vector<BVNodeId> args = ctx_.uf_args(ret);
                        retKind = ctx_.make_uf("kind:" + sym.substr(7), args, kKindWidth);
                    }
                    return {true, {}, true, ret, leftHeap(state), std::move(retPath), pathThrew, pathExc,
                            retFnRef, retFnEnv, retCtor, std::move(retGlob), std::move(retArr), retKind};
                }
                default:
                    if (inModuleInit_ && inst.op == Op::AccessorDef && !inst.operands.empty() &&
                        inst.keyIndex < mod_.keyConstants.size()) {
                        // A getter or setter of a class (or literal): that
                        // name of the object, as an accessor defineProperty
                        // makes (a function reading it on `this` follows its
                        // class's getter).
                        std::string target = state.heap.lookupObjPath(inst.operands[0]);
                        if (!target.empty()) target = state.heap.resolveObjPath(target);
                        if (!target.empty() && target.find('[') == std::string::npos) {
                            const std::string& name = mod_.keyConstants[inst.keyIndex];
                            initChangedNames_[target].insert(name);
                            const std::string at = target + ".__init_def" + std::to_string(initDefs_[target]++);
                            state.heap.writes[at + ".name"] = ctx_.make_const(hashStringLiteral(name), 64);
                            if (inst.operands.size() >= 2) state.heap.writes[at + ".get"] = toBV64(getVal(state, inst.operands[1]));
                            if (inst.operands.size() >= 3) state.heap.writes[at + ".set"] = toBV64(getVal(state, inst.operands[2]));
                            break;
                        }
                    }
                    if (inst.op == Op::PatternCheck && inst.operands.size() == 1 && inst.result != il::kNoValue) {
                        // A destructuring's source (bronze_pattern_check):
                        // itself, or a TypeError where it is undefined or null.
                        const il::ValueId src = inst.operands[0];
                        noteThrow(state, nullishKind(effKind(state, src)), state.heap);
                        state.values[inst.result] = toBV64(getVal(state, src));
                        state.heap.propagateAlias(src, inst.result);
                        if (state.arrayValues.count(src)) state.arrayValues[inst.result] = state.arrayValues[src];
                        if (state.globalRefs.count(src)) state.globalRefs[inst.result] = state.globalRefs[src];
                        if (state.undefValues.count(src)) state.undefValues.insert(inst.result);
                        if (state.heap.isStringValue(src) || state.hashedStrings.count(src))
                            state.hashedStrings.insert(inst.result);
                        setKind(state, inst.result, kindOf(state, src));
                        break;
                    }
                    if (!inModuleInit_ && (inst.op == Op::IterOpen || inst.op == Op::IterStep ||
                                           inst.op == Op::IterValue || inst.op == Op::IterClose)) {
                        // The iterator protocol (GetIterator, IteratorStep,
                        // its value, IteratorClose): each a call outside given
                        // its operands, in order, as `r[k]` on a value from
                        // outside is. What an iterator does (an array's, a
                        // generator, a Symbol.iterator a program defined) is
                        // not followed, so both versions are taken to see the
                        // same iteration of the same source; a counterexample
                        // from it is checked by running both, which does not
                        // follow iteration either, so it stays unknown.
                        const std::string opKey = il::opName(inst.op);
                        SymState probe = state;
                        const SymEvalOutcome out =
                            evalOpaqueCall(inst, "(" + opKey + ")", opKey, il::kNoValue, inst.operands, probe,
                                           "unsupported IL operation: " + opKey, false, true);
                        if (out.supported) {
                            state = std::move(probe);
                            break;
                        }
                    }
                    if (inModuleInit_) {
                        initSkipped(state, std::string("unsupported IL operation: ") + il::opName(inst.op));
                        initGuessInto(state, inst.result);
                        break;
                    }
                    return {false, std::string("unsupported IL operation: ") + il::opName(inst.op), false, zero64_, {}, {}, zero1_, zero1_};
            }
            if (inst.result != il::kNoValue && inst.type == il::Type::Bool) setKind(state, inst.result, kindConst(kKindBool));
            if (jumpedInPlace) break;
        }
        if (!jumpedInPlace) {
            return {false, "block terminated without Ret/Jump/Branch", false, zero64_, {}, {}, zero1_, zero1_};
        }
    }
}

const std::string* SymbolicIlBuilder::stringLiteralOf(const il::Function& fn, il::ValueId v) const {
    for (const auto& b : fn.blocks) {
        for (const auto& i : b.instructions) {
            if (i.result != v) continue;
            if (i.op == il::Op::Box && i.operands.empty() && i.keyIndex < mod_.keyConstants.size()) {
                return &mod_.keyConstants[i.keyIndex];
            }
            return nullptr;
        }
    }
    return nullptr;
}

bool SymbolicIlBuilder::typeofOnlyCompared(const il::Function& fn, il::ValueId v) const {
    using Op = il::Op;
    bool any = false;
    for (const auto& b : fn.blocks) {
        for (const auto& i : b.instructions) {
            for (il::ValueId u : i.target.args) if (u == v) return false;
            for (il::ValueId u : i.elseTarget.args) if (u == v) return false;
            bool uses = false;
            for (il::ValueId u : i.operands) uses = uses || u == v;
            if (!uses) continue;
            any = true;
            if (i.op == Op::StringInternProbe) {
                if (!typeofOnlyCompared(fn, i.result)) return false;
                continue;
            }
            const bool eq = i.op == Op::CmpEq || i.op == Op::StrictEq || i.op == Op::LooseEq || i.op == Op::CmpNe;
            if (!eq || i.operands.size() != 2) return false;
            const il::ValueId other = i.operands[0] == v ? i.operands[1] : i.operands[0];
            if (!stringLiteralOf(fn, other)) return false;
        }
    }
    return any;
}

BVNodeId SymbolicIlBuilder::givenValueSite(const il::Function& fn, const SymState& state, il::ValueId v,
                                           uint32_t inlineDepth) {
    // What evalTypeOfInst takes for a value given to the function: one with a
    // path that is not the function's own object, an array, a string, a
    // function or a call outside's result. Its site is that path.
    if (state.heap.isStringValue(v) || state.funcRefs.count(v) || state.arrayValues.count(v) ||
        state.globalRefs.count(v) || v == state.receiverId) {
        return 0;
    }
    const BVNodeId val = toBV64(getVal(state, v));
    if (auto c = capturedSite_.find(val); c != capturedSite_.end()) return c->second;
    if (isOpaqueResult(val)) return 0;
    if (val < ctx_.nodes().size() && ctx_.nodes()[val].op == BVOp::Const && (ctx_.nodes()[val].imm >> 48) == 0x00F0u) {
        return 0;   // a function
    }
    std::string path = state.heap.lookupObjPath(v);
    if (path.empty()) {
        if (inlineDepth == 0 && v >= fn.firstSourceParam() && v < fn.firstSourceParam() + fn.callerParamCount()) {
            path = "arg_" + std::to_string(v - fn.firstSourceParam());
        } else {
            return 0;
        }
    }
    const std::string resolved = state.heap.resolveObjPath(path);
    if (path.rfind("__local_", 0) == 0 || resolved.rfind("__local_", 0) == 0 ||
        state.heap.arrayPaths.count(resolved) || heapTable_.isArrayRoot(resolved) ||
        heapTable_.isStringRoot(path) || heapTable_.isCallbackRoot(path)) {
        return 0;
    }
    const std::string root = resolved.substr(0, resolved.find('.'));
    if (root != "this" && root.rfind("arg_", 0) != 0) return 0;   // a module's value is its own
    return ctx_.make_const(hashStringLiteral("given:" + resolved), 64);
}

std::string SymbolicIlBuilder::evalTypeOfInst(const il::Function& fn, const il::Instruction& inst,
                                              SymState& state, uint32_t inlineDepth) {
    using Op = il::Op;
    // A function, a string or an object is known by what the value is;
    // anything else by its kind, which may differ by path (`a ? null : 1`).
    std::string tag;
    BVNodeId kind = kindConst(kKindNumber);
    if (!inst.operands.empty()) {
        il::ValueId op0 = inst.operands[0];
        BVNodeId v0 = toBV64(getVal(state, op0));
        bool isFnTok = (v0 < ctx_.nodes().size() && ctx_.nodes()[v0].op == BVOp::Const &&
                        (ctx_.nodes()[v0].imm >> 48) == 0x00F0u);
        const std::string path = state.heap.lookupObjPath(op0);
        kind = effKind(state, op0);
        if (auto cap = capturedSite_.find(v0); cap != capturedSite_.end()) {
            // A variable of the function that made this one: undefined or
            // null by its kind, any other type an unknown of where it came from.
            if (inst.op != Op::TypeOfIs) return "typeof of a variable of the function that made this one";
            const auto kindIs = [&](uint64_t k) { return ctx_.make_binary(BVOp::Eq, kind, kindConst(k), 1); };
            BVNodeId hit;
            if (inst.immI32 == il::kTypeOfUndefined) {
                hit = kindIs(kKindNullish);
            } else {
                hit = ctx_.make_binary(
                    BVOp::And, kindIs(kKindNumber),
                    ctx_.make_uf("typeof", {cap->second, ctx_.make_const(static_cast<uint64_t>(inst.immI32), 64)}, 1), 1);
                if (inst.immI32 == il::kTypeOfObject) hit = ctx_.make_binary(BVOp::Or, hit, kindIs(kKindNull), 1);
                if (inst.immI32 == il::kTypeOfBoolean) hit = ctx_.make_binary(BVOp::Or, hit, kindIs(kKindBool), 1);
            }
            state.values[inst.result] = ctx_.make_ite(hit, floatMode_ ? f64One_ : one64_, zero64_);
            return {};
        }
        if (state.funcRefs.count(op0) || isFnTok || heapTable_.isCallbackRoot(path)) tag = "function";
        else if (state.heap.isStringValue(op0) || heapTable_.isStringRoot(path)) tag = "string";
        else if (kind == kindConst(kKindNumber) &&
                 (path.rfind("__local_", 0) == 0 || state.arrayValues.count(op0) ||
                  op0 == state.receiverId || state.heap.arrayPaths.count(state.heap.resolveObjPath(path)) ||
                  heapTable_.isArrayRoot(state.heap.resolveObjPath(path)))) tag = "object";
        else if (!path.empty() &&
                 (kind == kindConst(kKindNumber) ||
                  (op0 >= fn.firstSourceParam() && op0 < fn.firstSourceParam() + fn.callerParamCount() &&
                   inlineDepth == 0 && inst.op == Op::TypeOfIs))) {
            // A value given to the function (a parameter, a field of one):
            // an object if it is used as one, which may come later, else a
            // number. Which is a function of where it came from; its other
            // types (a function not yet called) are each an unknown test of
            // their own. A parameter is undefined or null only by its kind
            // (a field may be missing: that is unknown too).
            const std::string resolved = state.heap.resolveObjPath(path);
            const BVNodeId where = ctx_.make_const(hashStringLiteral(resolved), 64);
            const BVNodeId isObj = ctx_.make_uf("typeof:object", {where}, 1);
            if (inst.op == Op::TypeOfIs) {
                const bool isRoot = resolved.find('.') == std::string::npos;
                auto kindIs = [&](uint64_t k) {
                    for (uint64_t c = 0; c < 4; ++c) {
                        if (kind == kindConst(c)) return c == k ? one1_ : zero1_;
                    }
                    return ctx_.make_binary(BVOp::Eq, kind, kindConst(k), 1);
                };
                auto both = [&](BVNodeId a, BVNodeId b) {
                    return a == zero1_ || b == zero1_ ? zero1_ : a == one1_ ? b : b == one1_ ? a
                                                    : ctx_.make_binary(BVOp::And, a, b, 1);
                };
                const BVNodeId isNum = kindIs(kKindNumber);
                BVNodeId hit;
                if (inst.immI32 == il::kTypeOfObject) {
                    const BVNodeId obj = both(isNum, isObj), nul = kindIs(kKindNull);
                    hit = nul == zero1_ ? obj : ctx_.make_binary(BVOp::Or, obj, nul, 1);
                } else if (inst.immI32 == il::kTypeOfNumber) {
                    hit = both(isNum, ctx_.make_binary(BVOp::Xor, isObj, one1_, 1));
                } else if (inst.immI32 == il::kTypeOfUndefined && isRoot) {
                    hit = kindIs(kKindNullish);
                } else {
                    hit = both(isNum, ctx_.make_uf("typeof", {where, ctx_.make_const(static_cast<uint64_t>(inst.immI32), 64)}, 1));
                }
                state.values[inst.result] = ctx_.make_ite(hit, floatMode_ ? f64One_ : one64_, zero64_);
                return {};
            }
            // "object" or "number": six characters either way.
            BoundedSeq seq;
            seq.isString = true;
            seq.len = ctx_.make_const(6, 64);
            std::vector<BVNodeId> chars;
            for (size_t i = 0; i < 6; ++i) {
                seq.elems[i] = ctx_.make_ite(isObj, ctx_.make_const(static_cast<unsigned char>("object"[i]), 64),
                                             ctx_.make_const(static_cast<unsigned char>("number"[i]), 64));
                chars.push_back(seq.elems[i]);
            }
            storeBoundedSeqToNewLocal(state, inst.result, seq);
            state.arrayValues[inst.result] = std::move(chars);
            return {};
        }
    }
    static const char* const kNames[] = {"undefined", "object", "boolean", "number",
                                         "string", "symbol", "bigint", "function"};
    // What the kind says each kind's typeof is.
    auto isTag = [&](const char* name) -> BVNodeId {
        if (!tag.empty()) return tag == name ? one1_ : zero1_;
        const std::string n = name;
        auto kindIs = [&](uint64_t k) { return ctx_.make_binary(BVOp::Eq, kind, kindConst(k), 1); };
        if (n == "number") return kindIs(kKindNumber);
        if (n == "boolean") return kindIs(kKindBool);
        if (n == "undefined") return kindIs(kKindNullish);
        if (n == "object") return kindIs(kKindNull);
        return zero1_;
    };
    if (inst.op == Op::TypeOfIs) {
        const BVNodeId hit = (inst.immI32 >= 0 && inst.immI32 < il::kTypeOfNone) ? isTag(kNames[inst.immI32]) : zero1_;
        state.values[inst.result] = ctx_.make_ite(hit, floatMode_ ? f64One_ : one64_, zero64_);
        return {};
    }
    if (tag.empty()) {
        for (const char* n : {"number", "boolean", "undefined", "object"}) {
            const BVNodeId h = isTag(n);
            if (h == one1_) { tag = n; break; }
        }
    }
    if (tag.empty()) return "typeof a value whose type differs by path";
    evalBoxStringLiteral(tag, inst.result, state);
    return {};
}

}  // namespace bronze::check
