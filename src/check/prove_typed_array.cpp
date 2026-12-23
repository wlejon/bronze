#include "check/prove_typed_array.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cstdint>
#include <unordered_set>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using brass::verify::InitMemEnv;
using brass::verify::SymStore;

namespace {

constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr uint32_t kTypedArrayHeaderLow =
    (static_cast<uint32_t>(BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY) << 16) |
    static_cast<uint32_t>(BRONZE_ABI_TAG_OBJECT);

BVNodeId bAnd(BVContext& ctx, BVNodeId a, BVNodeId b) {
    const auto& ns = ctx.nodes();
    if (ns[a].op == BVOp::Const && ns[a].imm == 0) return a;
    if (ns[b].op == BVOp::Const && ns[b].imm == 0) return b;
    if (ns[a].op == BVOp::Const && ns[a].imm == 1) return b;
    if (ns[b].op == BVOp::Const && ns[b].imm == 1) return a;
    return ctx.make_binary(BVOp::And, a, b, 1);
}

BVNodeId bOr(BVContext& ctx, BVNodeId a, BVNodeId b) {
    const auto& ns = ctx.nodes();
    if (ns[a].op == BVOp::Const && ns[a].imm == 1) return a;
    if (ns[b].op == BVOp::Const && ns[b].imm == 1) return b;
    if (ns[a].op == BVOp::Const && ns[a].imm == 0) return b;
    if (ns[b].op == BVOp::Const && ns[b].imm == 0) return a;
    return ctx.make_binary(BVOp::Or, a, b, 1);
}

BVNodeId bNot(BVContext& ctx, BVNodeId a) {
    const auto& ns = ctx.nodes();
    if (ns[a].op == BVOp::Const) return ctx.make_const(ns[a].imm ? 0 : 1, 1);
    return ctx.make_unary(BVOp::Not, a, 1);
}

BVNodeId taRawToF64(BVContext& ctx, CertifiedTypedArrayKind kind, BVNodeId raw) {
    switch (kind) {
        case CertifiedTypedArrayKind::Int32:
            return ctx.make_unary(BVOp::SiToFp, ctx.make_sext(raw, 32), 64);
        case CertifiedTypedArrayKind::Uint32:
            return ctx.make_unary(BVOp::SiToFp, ctx.make_zext(raw, 32), 64);
        case CertifiedTypedArrayKind::Float32: {
            BVNodeId ext = ctx.make_unary(BVOp::FpExt, raw, 64);
            BVNodeId isNan = ctx.make_binary(BVOp::FNe, ext, ext, 1);
            return ctx.make_ite(isNan, ctx.make_const(0x7FF8000000000000ULL, 64), ext);
        }
        case CertifiedTypedArrayKind::Uint8:
            return ctx.make_unary(BVOp::SiToFp, ctx.make_zext(raw, 56), 64);
    }
    return ctx.make_const(0, 64);
}

void taF64ToRaw(BVContext& ctx,
                CertifiedTypedArrayKind kind,
                BVNodeId valF64,
                BVNodeId valKind,
                BVNodeId& outRaw,
                BVNodeId& outBadVal) {
    BVNodeId isNum = ctx.make_binary(BVOp::Eq, valKind, ctx.make_const(kKindNumber, kKindWidth), 1);
    if (kind == CertifiedTypedArrayKind::Float32) {
        outRaw = ctx.make_unary(BVOp::FpTrunc, valF64, 32);
        outBadVal = bNot(ctx, isNum);
        return;
    }
    // Matches `il_view_stubs.cpp:204` & `il_elem_view_fast.cpp:113`:
    // integer fast path requires `|val| < 2^63` (not NaN, Inf, or >= 2^63),
    // then `trunc(fptosi_i64(val))` to the target element width.
    BVNodeId absBits = ctx.make_binary(BVOp::And, valF64, ctx.make_const(0x7FFFFFFFFFFFFFFFULL, 64), 64);
    BVNodeId inRange = ctx.make_binary(BVOp::Ult, absBits, ctx.make_const(0x43E0000000000000ULL, 64), 1);
    BVNodeId ok = bAnd(ctx, isNum, inRange);
    outBadVal = bNot(ctx, ok);
    BVNodeId i64Val = ctx.make_unary(BVOp::FpToSi, valF64, 64);
    if (kind == CertifiedTypedArrayKind::Uint8) {
        outRaw = ctx.make_extract(i64Val, 7, 0);
    } else {
        outRaw = ctx.make_extract(i64Val, 31, 0);
    }
}

void taCheckIndex(BVContext& ctx,
                  BVNodeId idxF64,
                  BVNodeId idxKind,
                  uint32_t length,
                  BVNodeId& outIdx32,
                  BVNodeId& outOob) {
    BVNodeId isNum = ctx.make_binary(BVOp::Eq, idxKind, ctx.make_const(kKindNumber, kKindWidth), 1);
    // Exact match with `elem_index` in `il_elem_lowering.cpp:128`:
    // `idx32 = fptosi_i32(f)` and `sitofp_f64_i32(idx32) == f` (using FEq so NaN/Inf/fractions fail),
    // plus `ult(idx32, length)`.
    BVNodeId k32 = ctx.make_unary(BVOp::FpToSi, idxF64, 32);
    BVNodeId backF64 = ctx.make_unary(BVOp::SiToFp, ctx.make_sext(k32, 32), 64);
    BVNodeId exactInt = ctx.make_binary(BVOp::FEq, backF64, idxF64, 1);
    BVNodeId inBounds = ctx.make_binary(BVOp::Ult, k32, ctx.make_const(length, 32), 1);
    BVNodeId ok = bAnd(ctx, isNum, bAnd(ctx, exactInt, inBounds));
    outIdx32 = k32;
    outOob = bNot(ctx, ok);
}

BVNodeId float32ValuesDifferSameValue(BVContext& ctx, BVNodeId a, BVNodeId b) {
    BVNodeId aNan = bNot(ctx, ctx.make_binary(BVOp::FEq, a, a, 1));
    BVNodeId bNan = bNot(ctx, ctx.make_binary(BVOp::FEq, b, b, 1));
    BVNodeId bothNan = bAnd(ctx, aNan, bNan);
    BVNodeId ne = ctx.make_binary(BVOp::Ne, a, b, 1);
    return bAnd(ctx, ne, bNot(ctx, bothNan));
}

void seedConstBytes(BVContext& ctx, InitMemEnv& initMem, uint64_t addr, uint64_t val, uint32_t nbytes) {
    for (uint32_t b = 0; b < nbytes; ++b) {
        BVNodeId ba = ctx.make_const(addr + b, 64);
        BVNodeId bv = ctx.make_const((val >> (b * 8u)) & 0xFFu, 8);
        initMem.bytes.push_back({ba, bv, bv, {{}, addr + b}});
    }
}

void seedSymBytes(BVContext& ctx, InitMemEnv& initMem, uint64_t addr, BVNodeId symVal, uint32_t nbytes) {
    for (uint32_t b = 0; b < nbytes; ++b) {
        BVNodeId ba = ctx.make_const(addr + b, 64);
        BVNodeId bv = (nbytes == 1u) ? symVal : ctx.make_extract(symVal, b * 8u + 7u, b * 8u);
        initMem.bytes.push_back({ba, bv, bv, {{}, addr + b}});
    }
}

BVNodeId readMirByteAtConstAddr(BVContext& ctx,
                                const InitMemEnv& initMem,
                                const std::vector<SymStore>& stores,
                                uint64_t constAddr) {
    BVNodeId val = ctx.make_const(0, 8);
    for (const auto& entry : initMem.bytes) {
        uint64_t caddr = 0;
        if ((entry.key.terms.empty() && entry.key.offset == constAddr) ||
            (brass::verify::try_eval_const_u64(ctx, entry.addr, caddr) && caddr == constAddr)) {
            val = entry.val;
            break;
        }
    }
    BVNodeId addrNode = ctx.make_const(constAddr, 64);
    for (const auto& s : stores) {
        if (s.is_local_alloca || s.is_synthetic_stack_arg || s.num_bytes == 0) continue;
        const auto& ns = ctx.nodes();
        if (ns[s.guard].op == BVOp::Const && ns[s.guard].imm == 0) continue;
        uint64_t cBase = 0;
        const bool isConstBase = brass::verify::try_eval_const_u64(ctx, s.addr, cBase);
        for (uint32_t b = 0; b < s.num_bytes; ++b) {
            if (isConstBase && (cBase + b) != constAddr) continue;
            BVNodeId stAddr = (b == 0) ? s.addr : ctx.make_binary(BVOp::Add, s.addr, ctx.make_const(b, 64), 64);
            BVNodeId stByte = (s.num_bytes == 1u) ? s.val : ctx.make_extract(s.val, b * 8u + 7u, b * 8u);
            BVNodeId eq = isConstBase ? ctx.make_const(1, 1) : ctx.make_binary(BVOp::Eq, stAddr, addrNode, 1);
            BVNodeId hit = bAnd(ctx, s.guard, eq);
            const auto& ns2 = ctx.nodes();
            if (ns2[hit].op == BVOp::Const && ns2[hit].imm == 0) continue;
            val = (ns2[hit].op == BVOp::Const && ns2[hit].imm == 1) ? stByte : ctx.make_ite(hit, stByte, val);
        }
    }
    return val;
}

BVNodeId readMirElemAtConstAddr(BVContext& ctx,
                                const InitMemEnv& initMem,
                                const std::vector<SymStore>& stores,
                                uint64_t baseAddr,
                                uint32_t nbytes) {
    BVNodeId acc = readMirByteAtConstAddr(ctx, initMem, stores, baseAddr);
    for (uint32_t b = 1; b < nbytes; ++b) {
        BVNodeId hi = readMirByteAtConstAddr(ctx, initMem, stores, baseAddr + b);
        acc = ctx.make_concat(hi, acc);
    }
    return acc;
}

}  // namespace

uint32_t taElemBytes(CertifiedTypedArrayKind kind) noexcept {
    return (kind == CertifiedTypedArrayKind::Uint8) ? 1u : 4u;
}

uint32_t taElemBitWidth(CertifiedTypedArrayKind kind) noexcept {
    return taElemBytes(kind) * 8u;
}

int32_t taAbiKind(CertifiedTypedArrayKind kind) noexcept {
    switch (kind) {
        case CertifiedTypedArrayKind::Int32:   return BRONZE_ABI_TA_KIND_INT32;
        case CertifiedTypedArrayKind::Uint32:  return BRONZE_ABI_TA_KIND_UINT32;
        case CertifiedTypedArrayKind::Float32: return BRONZE_ABI_TA_KIND_FLOAT32;
        case CertifiedTypedArrayKind::Uint8:   return BRONZE_ABI_TA_KIND_UINT8;
    }
    return BRONZE_ABI_TA_KIND_INT32;
}

const char* taKindName(CertifiedTypedArrayKind kind) noexcept {
    switch (kind) {
        case CertifiedTypedArrayKind::Int32:   return "Int32Array";
        case CertifiedTypedArrayKind::Uint32:  return "Uint32Array";
        case CertifiedTypedArrayKind::Float32: return "Float32Array";
        case CertifiedTypedArrayKind::Uint8:   return "Uint8Array";
    }
    return "Int32Array";
}

bool validateTypedArrayParams(const CertifiedIlTvOptions& opts, size_t nParams, std::string& errOut) {
    if (opts.typedArrayParams.empty()) return true;
    if (!opts.floatMode) {
        errOut = "TypedArray certified TV requires floatMode = true";
        return false;
    }
    std::unordered_set<uint32_t> seen;
    for (const auto& tp : opts.typedArrayParams) {
        if (tp.paramIndex >= nParams) {
            errOut = "TypedArray parameter index " + std::to_string(tp.paramIndex) +
                     " out of range for function with " + std::to_string(nParams) + " parameter(s)";
            return false;
        }
        if (!seen.insert(tp.paramIndex).second) {
            errOut = "duplicate TypedArray contract for parameter index " + std::to_string(tp.paramIndex);
            return false;
        }
        if (tp.length == 0 || tp.length > kMaxCertifiedTypedArrayLength) {
            errOut = "TypedArray length must be in [1, " + std::to_string(kMaxCertifiedTypedArrayLength) + "]";
            return false;
        }
    }
    return true;
}

void CertifiedTaState::initFromSpecs(BVContext& ctx, const std::vector<CertifiedTypedArrayParam>& specs) {
    buffers.clear();
    buffers.reserve(specs.size());
    oob = ctx.make_const(0, 1);
    badVal = ctx.make_const(0, 1);
    for (const auto& sp : specs) {
        CertifiedTaBuffer buf;
        buf.paramIndex = sp.paramIndex;
        buf.kind = sp.kind;
        buf.length = sp.length;
        const uint32_t bw = taElemBitWidth(sp.kind);
        buf.elems.reserve(sp.length);
        for (uint32_t j = 0; j < sp.length; ++j) {
            buf.elems.push_back(ctx.make_var(
                "ta_" + std::to_string(sp.paramIndex) + "_" + std::to_string(j), bw, false));
        }
        buffers.push_back(std::move(buf));
    }
}

const CertifiedTaBuffer* CertifiedTaState::findByParam(uint32_t paramIndex, size_t* outSlot) const noexcept {
    for (size_t i = 0; i < buffers.size(); ++i) {
        if (buffers[i].paramIndex == paramIndex) {
            if (outSlot) *outSlot = i;
            return &buffers[i];
        }
    }
    return nullptr;
}

BVNodeId CertifiedTaState::readElementF64(BVContext& ctx,
                                          size_t slotIdx,
                                          BVNodeId idxF64,
                                          BVNodeId idxKind,
                                          BVNodeId guard) {
    const auto& buf = buffers[slotIdx];
    BVNodeId idx32 = 0, isOob = 0;
    taCheckIndex(ctx, idxF64, idxKind, buf.length, idx32, isOob);
    oob = bOr(ctx, oob, bAnd(ctx, guard, isOob));

    const uint32_t bw = taElemBitWidth(buf.kind);
    BVNodeId raw = ctx.make_const(0, bw);
    for (uint32_t j = 0; j < buf.length; ++j) {
        BVNodeId eqJ = ctx.make_binary(BVOp::Eq, idx32, ctx.make_const(j, 32), 1);
        raw = (j == 0) ? buf.elems[j] : ctx.make_ite(eqJ, buf.elems[j], raw);
    }
    return taRawToF64(ctx, buf.kind, raw);
}

void CertifiedTaState::writeElementF64(BVContext& ctx,
                                       size_t slotIdx,
                                       BVNodeId idxF64,
                                       BVNodeId idxKind,
                                       BVNodeId valF64,
                                       BVNodeId valKind,
                                       BVNodeId guard) {
    auto& buf = buffers[slotIdx];
    BVNodeId idx32 = 0, isOob = 0;
    taCheckIndex(ctx, idxF64, idxKind, buf.length, idx32, isOob);
    oob = bOr(ctx, oob, bAnd(ctx, guard, isOob));

    BVNodeId raw = 0, isBadVal = 0;
    taF64ToRaw(ctx, buf.kind, valF64, valKind, raw, isBadVal);
    badVal = bOr(ctx, badVal, bAnd(ctx, bAnd(ctx, guard, bNot(ctx, isOob)), isBadVal));

    BVNodeId effWrite = bAnd(ctx, guard, bAnd(ctx, bNot(ctx, isOob), bNot(ctx, isBadVal)));
    for (uint32_t j = 0; j < buf.length; ++j) {
        BVNodeId eqJ = ctx.make_binary(BVOp::Eq, idx32, ctx.make_const(j, 32), 1);
        BVNodeId doWrite = bAnd(ctx, effWrite, eqJ);
        const auto& ns = ctx.nodes();
        if (ns[doWrite].op == BVOp::Const && ns[doWrite].imm == 0) continue;
        buf.elems[j] = (ns[doWrite].op == BVOp::Const && ns[doWrite].imm == 1)
                           ? raw
                           : ctx.make_ite(doWrite, raw, buf.elems[j]);
    }
}

std::vector<std::vector<BVNodeId>> CertifiedTaState::snapshotElems() const {
    std::vector<std::vector<BVNodeId>> snap;
    snap.reserve(buffers.size());
    for (const auto& b : buffers) snap.push_back(b.elems);
    return snap;
}

void CertifiedTaState::restoreElems(const std::vector<std::vector<BVNodeId>>& snap) {
    const size_t n = std::min(buffers.size(), snap.size());
    for (size_t i = 0; i < n; ++i) buffers[i].elems = snap[i];
}

void CertifiedTaState::mergeElems(BVContext& ctx,
                                  BVNodeId cond,
                                  const std::vector<std::vector<BVNodeId>>& thenSnap,
                                  const std::vector<std::vector<BVNodeId>>& elseSnap) {
    const size_t n = std::min({buffers.size(), thenSnap.size(), elseSnap.size()});
    for (size_t i = 0; i < n; ++i) {
        const size_t len = std::min({buffers[i].elems.size(), thenSnap[i].size(), elseSnap[i].size()});
        for (size_t j = 0; j < len; ++j) {
            if (thenSnap[i][j] == elseSnap[i][j]) {
                buffers[i].elems[j] = thenSnap[i][j];
            } else {
                buffers[i].elems[j] = ctx.make_ite(cond, thenSnap[i][j], elseSnap[i][j]);
            }
        }
    }
}

BVNodeId buildTaBuffersDiff(BVContext& ctx, const CertifiedTaState& a, const CertifiedTaState& b) {
    BVNodeId diff = ctx.make_const(0, 1);
    const size_t n = std::min(a.buffers.size(), b.buffers.size());
    for (size_t i = 0; i < n; ++i) {
        const auto& ba = a.buffers[i];
        const auto& bb = b.buffers[i];
        const size_t len = std::min(ba.elems.size(), bb.elems.size());
        for (size_t j = 0; j < len; ++j) {
            if (ba.elems[j] == bb.elems[j]) continue;
            BVNodeId elemDiff = (ba.kind == CertifiedTypedArrayKind::Float32)
                                    ? float32ValuesDifferSameValue(ctx, ba.elems[j], bb.elems[j])
                                    : ctx.make_binary(BVOp::Ne, ba.elems[j], bb.elems[j], 1);
            diff = bOr(ctx, diff, elemDiff);
        }
    }
    return diff;
}

std::vector<BVNodeId> seedMirTypedArrayEnv(BVContext& ctx,
                                           const CertifiedTaState& initialState,
                                           InitMemEnv& initMem) {
    // Seed TLS pristine TypedArray length table & prototype epoch so inline
    // `arr.length` (`typed_array_chain_pristine`) takes the fast path cleanly.
    seedConstBytes(ctx, initMem, kMirSymTaTlsBase + BRONZE_TLS_PROTO_EPOCH_OFF, 1ULL, 8);
    seedConstBytes(ctx, initMem, kMirSymTaTlsBase + BRONZE_TLS_TA_LENGTH_TBL_OFF, kMirSymTaTblBase, 8);
    seedConstBytes(ctx, initMem, kMirSymTaTblBase + BRONZE_ABI_TA_LENGTH_TBL_EPOCH_OFFSET, 1ULL, 8);
    for (uint32_t k = 0; k < BRONZE_ABI_TA_KIND_COUNT; ++k) {
        seedConstBytes(ctx, initMem,
                       kMirSymTaTblBase + BRONZE_ABI_TA_LENGTH_TBL_SHAPES_OFFSET + static_cast<uint64_t>(k) * 8ULL,
                       kMirSymTaShapeBase + static_cast<uint64_t>(k) * 8ULL, 8);
    }

    std::vector<BVNodeId> boxedParams;
    boxedParams.reserve(initialState.buffers.size());
    for (size_t s = 0; s < initialState.buffers.size(); ++s) {
        const auto& buf = initialState.buffers[s];
        const uint64_t hdrAddr = kMirSymTaHdrBase + static_cast<uint64_t>(s) * kMirSymTaHdrStride;
        const uint64_t dataAddr = kMirSymTaDataBase + static_cast<uint64_t>(s) * kMirSymTaDataStride;
        const int32_t abiK = taAbiKind(buf.kind);
        const uint64_t shapeWord = kMirSymTaShapeBase + static_cast<uint64_t>(abiK) * 8ULL;

        seedConstBytes(ctx, initMem, hdrAddr + 0, kTypedArrayHeaderLow, 4);
        seedConstBytes(ctx, initMem, hdrAddr + BRONZE_ABI_OBJ_SHAPE_OFFSET, shapeWord, 8);
        seedConstBytes(ctx, initMem, hdrAddr + BRONZE_ABI_TA_LENGTH_OFFSET, buf.length, 4);
        seedConstBytes(ctx, initMem, hdrAddr + BRONZE_ABI_TA_KIND_OFFSET, static_cast<uint32_t>(abiK), 4);
        seedConstBytes(ctx, initMem, hdrAddr + BRONZE_ABI_TA_DATAPTR_OFFSET, dataAddr, 8);

        const uint32_t eb = taElemBytes(buf.kind);
        for (uint32_t j = 0; j < buf.length; ++j) {
            seedSymBytes(ctx, initMem, dataAddr + static_cast<uint64_t>(j) * eb, buf.elems[j], eb);
        }
        boxedParams.push_back(ctx.make_const(hdrAddr | kObjectTagBits, 64));
    }
    return boxedParams;
}

void checkMirTypedArrayFinalState(BVContext& ctx,
                                  const CertifiedTaState& expectedState,
                                  const InitMemEnv& initMem,
                                  const std::vector<SymStore>& mirStores,
                                  BVNodeId& outExternalStore,
                                  BVNodeId& outBufferDiff) {
    // 1. Every non-local store byte in Brass MIR MUST lie strictly inside a declared
    //    TypedArray backing buffer `[dataAddr_s, dataAddr_s + length_s * elemBytes_s)`.
    for (const auto& st : mirStores) {
        if (st.is_local_alloca || st.is_synthetic_stack_arg || st.num_bytes == 0) continue;
        const auto& ns = ctx.nodes();
        if (ns[st.guard].op == BVOp::Const && ns[st.guard].imm == 0) continue;
        for (uint32_t b = 0; b < st.num_bytes; ++b) {
            BVNodeId bAddr = (b == 0) ? st.addr : ctx.make_binary(BVOp::Add, st.addr, ctx.make_const(b, 64), 64);
            BVNodeId inAnyBuf = ctx.make_const(0, 1);
            for (size_t s = 0; s < expectedState.buffers.size(); ++s) {
                const auto& buf = expectedState.buffers[s];
                const uint64_t lo = kMirSymTaDataBase + static_cast<uint64_t>(s) * kMirSymTaDataStride;
                const uint64_t hi = lo + static_cast<uint64_t>(buf.length) * taElemBytes(buf.kind);
                BVNodeId geLo = ctx.make_binary(BVOp::Uge, bAddr, ctx.make_const(lo, 64), 1);
                BVNodeId ltHi = ctx.make_binary(BVOp::Ult, bAddr, ctx.make_const(hi, 64), 1);
                inAnyBuf = bOr(ctx, inAnyBuf, bAnd(ctx, geLo, ltHi));
            }
            outExternalStore = bOr(ctx, outExternalStore, bAnd(ctx, st.guard, bNot(ctx, inAnyBuf)));
        }
    }

    // 2. Compare final bytes of every TypedArray element against `expectedState`.
    outBufferDiff = ctx.make_const(0, 1);
    for (size_t s = 0; s < expectedState.buffers.size(); ++s) {
        const auto& buf = expectedState.buffers[s];
        const uint64_t dataAddr = kMirSymTaDataBase + static_cast<uint64_t>(s) * kMirSymTaDataStride;
        const uint32_t eb = taElemBytes(buf.kind);
        for (uint32_t j = 0; j < buf.length; ++j) {
            BVNodeId mirElem = readMirElemAtConstAddr(
                ctx, initMem, mirStores, dataAddr + static_cast<uint64_t>(j) * eb, eb);
            if (mirElem == buf.elems[j]) continue;
            BVNodeId elemDiff = (buf.kind == CertifiedTypedArrayKind::Float32)
                                    ? float32ValuesDifferSameValue(ctx, buf.elems[j], mirElem)
                                    : ctx.make_binary(BVOp::Ne, buf.elems[j], mirElem, 1);
            outBufferDiff = bOr(ctx, outBufferDiff, elemDiff);
        }
    }
}

}  // namespace bronze::check
