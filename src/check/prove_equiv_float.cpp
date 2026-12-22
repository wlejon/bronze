#include "check/prove_equiv_heap.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

BVNodeId makeF64ConstNode(BVContext& ctx, double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(double));
    return ctx.make_const(bits, 64);
}

BVNodeId evalFloatToInt32Node(BVContext& ctx, BVNodeId f64) {
    if (!ctx.is_raw_no_rewrite()) {
        struct ExactInt32 {
            BVNodeId val32 = UINT32_MAX;
            uint64_t maxAbs = UINT64_MAX;
        };
        auto absI64 = [](int64_t v) -> uint64_t {
            return (v == INT64_MIN) ? (1ULL << 63) : static_cast<uint64_t>(v < 0 ? -v : v);
        };
        auto extractExact = [&](auto& self, BVNodeId id, int depth) -> ExactInt32 {
            if (depth < 0 || id >= ctx.nodes().size()) return {};
            const brass::verify::BVNode n = ctx.nodes()[id];
            if (n.width != 64) return {};
            if (n.op == BVOp::Const) {
                double d = 0.0;
                std::memcpy(&d, &n.imm, sizeof(double));
                if (!std::isfinite(d) || std::trunc(d) != d || std::fabs(d) > 9007199254740992.0) return {};
                const int64_t iv = static_cast<int64_t>(d);
                return {ctx.make_const(static_cast<uint32_t>(iv), 32), absI64(iv)};
            }
            if (n.op == BVOp::SiToFp && n.a < ctx.nodes().size()) {
                const brass::verify::BVNode a = ctx.nodes()[n.a];
                const auto ia = ctx.interval(n.a);
                const uint64_t ma = std::max(absI64(ia.smin), absI64(ia.smax));
                if (ma > (1ULL << 53)) return {};
                if (a.width == 32) return {n.a, ma};
                if (a.width > 0 && a.width < 32) return {ctx.make_sext(n.a, 32 - a.width), ma};
                if (a.width == 64 && (a.op == BVOp::SExt || a.op == BVOp::ZExt) && a.a < ctx.nodes().size()) {
                    const uint32_t iw = ctx.nodes()[a.a].width;
                    if (iw == 32) return {a.a, ma};
                    if (iw > 0 && iw < 32) {
                        BVNodeId v32 = (a.op == BVOp::SExt) ? ctx.make_sext(a.a, 32 - iw) : ctx.make_zext(a.a, 32 - iw);
                        return {v32, ma};
                    }
                }
                if (a.width == 64) return {ctx.make_extract(n.a, 31, 0), ma};
                return {};
            }
            if (n.op == BVOp::Ite) {
                const brass::verify::BVNode cn = ctx.nodes()[n.a];
                if (cn.op == BVOp::FNe && cn.a == cn.b && cn.a == n.c) return self(self, n.c, depth - 1);
                if (cn.op == BVOp::FEq && cn.a == cn.b && cn.a == n.b) return self(self, n.b, depth - 1);
                auto tb = self(self, n.b, depth - 1);
                auto tc = self(self, n.c, depth - 1);
                if (tb.val32 != UINT32_MAX && tc.val32 != UINT32_MAX) {
                    return {ctx.make_ite(n.a, tb.val32, tc.val32), std::max(tb.maxAbs, tc.maxAbs)};
                }
                return {};
            }
            if (n.op == BVOp::FNeg) {
                auto ea = self(self, n.a, depth - 1);
                if (ea.val32 != UINT32_MAX) return {ctx.make_unary(BVOp::Neg, ea.val32, 32), ea.maxAbs};
                return {};
            }
            if (n.op == BVOp::FAdd || n.op == BVOp::FSub) {
                auto ea = self(self, n.a, depth - 1);
                auto eb = self(self, n.b, depth - 1);
                if (ea.val32 != UINT32_MAX && eb.val32 != UINT32_MAX &&
                    ea.maxAbs <= (1ULL << 53) && eb.maxAbs <= (1ULL << 53) - ea.maxAbs) {
                    BVNodeId r = ctx.make_binary(n.op == BVOp::FAdd ? BVOp::Add : BVOp::Sub, ea.val32, eb.val32, 32);
                    return {r, ea.maxAbs + eb.maxAbs};
                }
                return {};
            }
            if (n.op == BVOp::FMul) {
                auto ea = self(self, n.a, depth - 1);
                auto eb = self(self, n.b, depth - 1);
                if (ea.val32 != UINT32_MAX && eb.val32 != UINT32_MAX &&
                    ea.maxAbs <= (1ULL << 53) && eb.maxAbs <= (1ULL << 53) &&
                    (eb.maxAbs == 0 || ea.maxAbs <= (1ULL << 53) / eb.maxAbs)) {
                    // Product fits in [-2^53, 2^53] with zero IEEE-754 rounding, so
                    // ToInt32(double(a) * double(b)) == (a * b) mod 2^32 identically.
                    return {ctx.make_binary(BVOp::Mul, ea.val32, eb.val32, 32), ea.maxAbs * eb.maxAbs};
                }
                return {};
            }
            return {};
        };
        auto exact = extractExact(extractExact, f64, 8);
        if (exact.val32 != UINT32_MAX) return exact.val32;
    }

    BVNodeId sign1 = ctx.make_extract(f64, 63, 63);
    BVNodeId exp64 = ctx.make_zext(ctx.make_extract(f64, 62, 52), 53);
    BVNodeId mant64 = ctx.make_zext(ctx.make_extract(f64, 51, 0), 12);
    BVNodeId sig64 = ctx.make_binary(BVOp::Or, mant64, ctx.make_const(1ULL << 52, 64));
    BVNodeId outOfRange = ctx.make_binary(
        BVOp::Or,
        ctx.make_binary(BVOp::Ult, exp64, ctx.make_const(1023, 64), 1),
        ctx.make_binary(BVOp::Uge, exp64, ctx.make_const(1107, 64), 1), 1);
    BVNodeId isRsh = ctx.make_binary(BVOp::Ule, exp64, ctx.make_const(1075, 64), 1);
    BVNodeId rshAmt = ctx.make_binary(
        BVOp::And, ctx.make_binary(BVOp::Sub, ctx.make_const(1075, 64), exp64), ctx.make_const(63, 64));
    BVNodeId lshAmt = ctx.make_binary(
        BVOp::And, ctx.make_binary(BVOp::Sub, exp64, ctx.make_const(1075, 64)), ctx.make_const(63, 64));
    BVNodeId mag64 = ctx.make_ite(
        isRsh, ctx.make_binary(BVOp::LShr, sig64, rshAmt), ctx.make_binary(BVOp::Shl, sig64, lshAmt));
    BVNodeId signed64 = ctx.make_ite(sign1, ctx.make_unary(BVOp::Neg, mag64), mag64);
    return ctx.make_ite(outOfRange, ctx.make_const(0, 32), ctx.make_extract(signed64, 31, 0));
}

BVNodeId roundSignedInt64AsDouble(BVContext& ctx, BVNodeId val) {
    const brass::verify::BVNode n = ctx.nodes()[val];
    if (n.op == BVOp::Const) {
        int64_t sv = static_cast<int64_t>(n.imm);
        double dv = static_cast<double>(sv);
        return ctx.make_const(static_cast<uint64_t>(static_cast<int64_t>(dv)), 64);
    }
    BVNodeId zero64 = ctx.make_const(0, 64);
    BVNodeId one64 = ctx.make_const(1, 64);
    BVNodeId isNeg = ctx.make_binary(BVOp::Slt, val, zero64, 1);
    BVNodeId mag = ctx.make_ite(isNeg, ctx.make_unary(BVOp::Neg, val), val);
    BVNodeId roundedMag = mag;
    for (uint32_t k = 1; k <= 9; ++k) {
        BVNodeId top = ctx.make_binary(BVOp::LShr, mag, ctx.make_const(52 + k, 64));
        BVNodeId inBinade = ctx.make_binary(BVOp::Eq, top, one64, 1);
        BVNodeId halfBit = ctx.make_extract(mag, k - 1, k - 1);
        BVNodeId lsbBit = ctx.make_extract(mag, k, k);
        BVNodeId stickyBit = (k > 1)
            ? ctx.make_binary(BVOp::Ne, ctx.make_extract(mag, k - 2, 0), ctx.make_const(0, k - 1), 1)
            : ctx.make_const(0, 1);
        BVNodeId roundUp1 = ctx.make_binary(BVOp::And, halfBit, ctx.make_binary(BVOp::Or, lsbBit, stickyBit, 1), 1);
        BVNodeId shifted = ctx.make_binary(BVOp::LShr, mag, ctx.make_const(k, 64));
        BVNodeId roundedShifted = ctx.make_binary(BVOp::Add, shifted, ctx.make_zext(roundUp1, 63));
        BVNodeId binadeMag = ctx.make_binary(BVOp::Shl, roundedShifted, ctx.make_const(k, 64));
        roundedMag = ctx.make_ite(inBinade, binadeMag, roundedMag);
    }
    return ctx.make_ite(isNeg, ctx.make_unary(BVOp::Neg, roundedMag), roundedMag);
}

BVNodeId evalFloatFloorSymbolic(BVContext& ctx, BVNodeId a) {
    BVNodeId sign1 = ctx.make_extract(a, 63, 63);
    BVNodeId exp64 = ctx.make_zext(ctx.make_extract(a, 62, 52), 53);
    BVNodeId mag64 = ctx.make_binary(BVOp::And, a, ctx.make_const(0x7FFFFFFFFFFFFFFFULL, 64));
    BVNodeId isZeroOrLarge = ctx.make_binary(
        BVOp::Or, ctx.make_binary(BVOp::Eq, mag64, ctx.make_const(0, 64), 1),
        ctx.make_binary(BVOp::Uge, exp64, ctx.make_const(1075, 64), 1), 1);
    BVNodeId isSubUnit = ctx.make_binary(BVOp::Ult, exp64, ctx.make_const(1023, 64), 1);
    BVNodeId subUnitRes = ctx.make_ite(sign1, makeF64ConstNode(ctx, -1.0), ctx.make_const(0, 64));

    BVNodeId isMid = ctx.make_binary(
        BVOp::And, ctx.make_binary(BVOp::Uge, exp64, ctx.make_const(1023, 64), 1),
        ctx.make_binary(BVOp::Ult, exp64, ctx.make_const(1075, 64), 1), 1);
    BVNodeId k = ctx.make_ite(isMid, ctx.make_binary(BVOp::Sub, ctx.make_const(1075, 64), exp64),
                              ctx.make_const(1, 64));
    BVNodeId ulp = ctx.make_binary(BVOp::Shl, ctx.make_const(1, 64), k);
    BVNodeId fracMask = ctx.make_binary(BVOp::Sub, ulp, ctx.make_const(1, 64));
    BVNodeId truncBits = ctx.make_binary(BVOp::And, a, ctx.make_unary(BVOp::Not, fracMask));
    BVNodeId hasFrac = ctx.make_binary(BVOp::Ne, ctx.make_binary(BVOp::And, a, fracMask), ctx.make_const(0, 64), 1);
    BVNodeId midRes = ctx.make_ite(ctx.make_binary(BVOp::And, sign1, hasFrac, 1),
                                   ctx.make_binary(BVOp::Add, truncBits, ulp), truncBits);
    return ctx.make_ite(isZeroOrLarge, a, ctx.make_ite(isSubUnit, subUnitRes, midRes));
}

BVNodeId evalFloatCeilSymbolic(BVContext& ctx, BVNodeId a) {
    return ctx.make_unary(BVOp::FNeg, evalFloatFloorSymbolic(ctx, ctx.make_unary(BVOp::FNeg, a, 64)), 64);
}

BVNodeId evalFloatTruncSymbolic(BVContext& ctx, BVNodeId a) {
    return ctx.make_unary(BVOp::FTrunc, a, 64);
}

BVNodeId evalFloatRoundSymbolic(BVContext& ctx, BVNodeId a) {
    BVNodeId sign1 = ctx.make_extract(a, 63, 63);
    BVNodeId exp64 = ctx.make_zext(ctx.make_extract(a, 62, 52), 53);
    BVNodeId mant64 = ctx.make_zext(ctx.make_extract(a, 51, 0), 12);
    BVNodeId mag64 = ctx.make_binary(BVOp::And, a, ctx.make_const(0x7FFFFFFFFFFFFFFFULL, 64));
    BVNodeId posZero = ctx.make_const(0, 64);
    BVNodeId negZero = makeF64ConstNode(ctx, -0.0);
    BVNodeId posOne = makeF64ConstNode(ctx, 1.0);
    BVNodeId negOne = makeF64ConstNode(ctx, -1.0);

    BVNodeId isZeroOrLarge = ctx.make_binary(
        BVOp::Or, ctx.make_binary(BVOp::Eq, mag64, posZero, 1),
        ctx.make_binary(BVOp::Uge, exp64, ctx.make_const(1075, 64), 1), 1);
    BVNodeId isLtHalf = ctx.make_binary(BVOp::Ult, exp64, ctx.make_const(1022, 64), 1);
    BVNodeId ltHalfRes = ctx.make_ite(sign1, negZero, posZero);
    BVNodeId isHalfToOne = ctx.make_binary(BVOp::Eq, exp64, ctx.make_const(1022, 64), 1);
    BVNodeId negHalfToOne = ctx.make_ite(ctx.make_binary(BVOp::Eq, mant64, posZero, 1), negZero, negOne);
    BVNodeId halfToOneRes = ctx.make_ite(sign1, negHalfToOne, posOne);

    BVNodeId isMid = ctx.make_binary(
        BVOp::And, ctx.make_binary(BVOp::Uge, exp64, ctx.make_const(1023, 64), 1),
        ctx.make_binary(BVOp::Ult, exp64, ctx.make_const(1075, 64), 1), 1);
    BVNodeId k = ctx.make_ite(isMid, ctx.make_binary(BVOp::Sub, ctx.make_const(1075, 64), exp64),
                              ctx.make_const(1, 64));
    BVNodeId ulp = ctx.make_binary(BVOp::Shl, ctx.make_const(1, 64), k);
    BVNodeId halfUlp = ctx.make_binary(BVOp::Shl, ctx.make_const(1, 64), ctx.make_binary(BVOp::Sub, k, ctx.make_const(1, 64)));
    BVNodeId fracMask = ctx.make_binary(BVOp::Sub, ulp, ctx.make_const(1, 64));
    BVNodeId fracBits = ctx.make_binary(BVOp::And, a, fracMask);
    BVNodeId truncBits = ctx.make_binary(BVOp::And, a, ctx.make_unary(BVOp::Not, fracMask));
    BVNodeId roundAway = ctx.make_ite(sign1, ctx.make_binary(BVOp::Ugt, fracBits, halfUlp, 1),
                                      ctx.make_binary(BVOp::Uge, fracBits, halfUlp, 1));
    BVNodeId midRes = ctx.make_ite(roundAway, ctx.make_binary(BVOp::Add, truncBits, ulp), truncBits);
    return ctx.make_ite(isZeroOrLarge, a,
                        ctx.make_ite(isLtHalf, ltHalfRes,
                                     ctx.make_ite(isHalfToOne, halfToOneRes, midRes)));
}

BVNodeId evalFloatPowSymbolic(BVContext& ctx, BVNodeId base64, BVNodeId exp64, bool& ok) {
    ok = true;
    const brass::verify::BVNode eNode = ctx.nodes()[exp64];
    if (eNode.op == BVOp::Const) {
        double expD = 0.0;
        std::memcpy(&expD, &eNode.imm, sizeof(double));
        if (expD == 0.0) return makeF64ConstNode(ctx, 1.0);
        if (expD == 1.0) return ctx.make_binary(BVOp::FAdd, base64, makeF64ConstNode(ctx, -0.0), 64);
        if (expD == 2.0) return ctx.make_binary(BVOp::FMul, base64, base64, 64);
        if (expD == 3.0) {
            BVNodeId sq = ctx.make_binary(BVOp::FMul, base64, base64, 64);
            return ctx.make_binary(BVOp::FMul, sq, base64, 64);
        }
        if (expD == 4.0) {
            BVNodeId sq = ctx.make_binary(BVOp::FMul, base64, base64, 64);
            return ctx.make_binary(BVOp::FMul, sq, sq, 64);
        }
    }
    ok = false;
    return ctx.make_const(0, 64);
}

}  // namespace bronze::check
