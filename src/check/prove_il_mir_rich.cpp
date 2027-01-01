#include "check/prove_il_mir_rich_internal.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/certified_vc_internal.hpp>
#include <verify/mir_sym_exec.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bronze::check {

using BrassEquivStatus = brass::verify::EquivStatus;
using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;
using brass::verify::CertifiedMirEquivOptions;
using brass::verify::CertifiedMirEquivResult;
using brass::verify::EquivOptions;
using brass::verify::EquivResult;
using brass::verify::InitMemEnv;
using brass::verify::SymExecOutput;
using brass::verify::SymExecRegionConfig;
using brass::verify::SymStore;
using brass::verify::certified_vc_detail::ExpectedVcItem;
using brass::verify::certified_vc_detail::fail_cert;
using brass::verify::certified_vc_detail::solve_vc_list_certified_result;
using brass::verify::certified_vc_detail::verify_vc_list_result_zero_sat;

namespace rich_detail {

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

BVNodeId isF64NaN(BVContext& ctx, BVNodeId f) {
    return bNot(ctx, ctx.make_binary(BVOp::FEq, f, f, 1));
}

BVNodeId floatSameValueDiff(BVContext& ctx, BVNodeId a, BVNodeId b) {
    BVNodeId bothNan = bAnd(ctx, isF64NaN(ctx, a), isF64NaN(ctx, b));
    return bAnd(ctx, ctx.make_binary(BVOp::Ne, a, b, 1), bNot(ctx, bothNan));
}

BVNodeId jsBoolTruth(BVContext& ctx, BVNodeId v) {
    return bAnd(ctx, ctx.make_binary(BVOp::FEq, v, v, 1),
                ctx.make_binary(BVOp::FNe, v, ctx.make_const(0, 64), 1));
}

BVNodeId encodeValAsBronzeAbi64(BVContext& ctx, BVNodeId val64, BVNodeId kind) {
    BVNodeId isBool = ctx.make_binary(BVOp::Eq, kind, ctx.make_const(kKindBool, kKindWidth), 1);
    BVNodeId isUndef = ctx.make_binary(BVOp::Eq, kind, ctx.make_const(kKindNullish, kKindWidth), 1);
    BVNodeId isNull = ctx.make_binary(BVOp::Eq, kind, ctx.make_const(kKindNull, kKindWidth), 1);
    BVNodeId asBool = ctx.make_ite(
        ctx.make_binary(BVOp::Ne, val64, ctx.make_const(0, 64), 1),
        ctx.make_const(BRONZE_ABI_TRUE_BITS, 64),
        ctx.make_const(BRONZE_ABI_FALSE_BITS, 64));
    BVNodeId r = ctx.make_ite(isBool, asBool, val64);
    r = ctx.make_ite(isUndef, ctx.make_const(BRONZE_ABI_UNDEFINED_BITS, 64), r);
    return ctx.make_ite(isNull, ctx.make_const(BRONZE_ABI_NULL_BITS, 64), r);
}

BVNodeId abi64DiffFromSym(BVContext& ctx, BVNodeId ilVal, BVNodeId ilKind, BVNodeId mirBits) {
    BVNodeId expected = encodeValAsBronzeAbi64(ctx, ilVal, ilKind);
    BVNodeId isNum = ctx.make_binary(BVOp::Eq, ilKind, ctx.make_const(kKindNumber, kKindWidth), 1);
    BVNodeId mirIsNum = ctx.make_binary(BVOp::Ule, mirBits, ctx.make_const(BRONZE_ABI_NUMBER_MAX_BITS, 64), 1);
    BVNodeId numDiff = bOr(ctx, bNot(ctx, mirIsNum), floatSameValueDiff(ctx, expected, mirBits));
    BVNodeId tagDiff = ctx.make_binary(BVOp::Ne, expected, mirBits, 1);
    return ctx.make_ite(isNum, numDiff, tagDiff);
}

void seedConstBytes(BVContext& ctx, InitMemEnv& initMem, uint64_t addr, uint64_t val, uint32_t nbytes) {
    for (uint32_t b = 0; b < nbytes; ++b) {
        BVNodeId ba = ctx.make_const(addr + b, 64);
        BVNodeId bv = ctx.make_const((val >> (b * 8u)) & 0xFFu, 8);
        initMem.bytes.push_back({ba, bv, bv, {{}, addr + b}});
    }
}

void seedSymBytes64(BVContext& ctx, InitMemEnv& initMem, uint64_t addr, BVNodeId sym64) {
    for (uint32_t b = 0; b < 8u; ++b) {
        BVNodeId ba = ctx.make_const(addr + b, 64);
        BVNodeId bv = ctx.make_extract(sym64, b * 8u + 7u, b * 8u);
        initMem.bytes.push_back({ba, bv, bv, {{}, addr + b}});
    }
}

BVNodeId readMirByte(BVContext& ctx, const InitMemEnv& initMem, const std::vector<SymStore>& stores, uint64_t addr) {
    BVNodeId val = ctx.make_const(0, 8);
    for (const auto& entry : initMem.bytes) {
        uint64_t caddr = 0;
        if ((entry.key.terms.empty() && entry.key.offset == addr) ||
            (brass::verify::try_eval_const_u64(ctx, entry.addr, caddr) && caddr == addr)) {
            val = entry.val;
            break;
        }
    }
    BVNodeId addrNode = ctx.make_const(addr, 64);
    for (const auto& s : stores) {
        if (s.is_local_alloca || s.is_synthetic_stack_arg || s.num_bytes == 0) continue;
        const auto& ns = ctx.nodes();
        if (ns[s.guard].op == BVOp::Const && ns[s.guard].imm == 0) continue;
        uint64_t cBase = 0;
        const bool isConstBase = brass::verify::try_eval_const_u64(ctx, s.addr, cBase);
        for (uint32_t b = 0; b < s.num_bytes; ++b) {
            if (isConstBase && (cBase + b) != addr) continue;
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

BVNodeId readMirWord64(BVContext& ctx, const InitMemEnv& initMem, const std::vector<SymStore>& stores, uint64_t addr) {
    BVNodeId acc = readMirByte(ctx, initMem, stores, addr);
    for (uint32_t b = 1; b < 8u; ++b) {
        acc = ctx.make_concat(readMirByte(ctx, initMem, stores, addr + b), acc);
    }
    return acc;
}

uint64_t envAddr(uint32_t depth) noexcept {
    return kMirSymEnvBase + static_cast<uint64_t>(depth) * kMirSymEnvStride;
}

uint64_t envSlotAddr(uint32_t depth, uint32_t index) noexcept {
    return envAddr(depth) + BRONZE_ABI_ENV_SLOTS_OFFSET + static_cast<uint64_t>(index) * 8ULL;
}

CertifiedMirEquivOptions toBrassCertOpts(const CertifiedIlTvOptions& opts) {
    CertifiedMirEquivOptions c;
    c.raw_no_rewrite = opts.rawNoRewrite;
    c.prefer_lrat_only = opts.preferLratOnly;
    c.retain_sat_proof = opts.retainSatProof;
    c.equiv_opts.max_sat_conflicts = opts.maxSatConflicts;
    c.equiv_opts.loop_unroll_bound = opts.loopUnrollBound;
    return c;
}

void RichEnvState::initFromSpecs(BVContext& ctx, const std::vector<CertifiedEnvSlot>& envSpecs,
                                 int32_t domainMin, int32_t domainMax, BVNodeId& inoutGuard) {
        specs = envSpecs;
        slots.reserve(envSpecs.size());
        BVNodeId zero1 = ctx.make_const(0, 1);
        BVNodeId one1 = ctx.make_const(1, 1);
        BVNodeId zero64 = ctx.make_const(0, 64);
        for (size_t i = 0; i < envSpecs.size(); ++i) {
            const auto& sp = envSpecs[i];
            slotIndex[{sp.depth, sp.index}] = i;
            if (!sp.initialized) {
                slots.push_back({zero64, ctx.make_const(kKindNullish, kKindWidth), one1});
                continue;
            }
            const std::string pfx = "env_" + std::to_string(sp.depth) + "_" + std::to_string(sp.index);
            BVNodeId n32 = ctx.make_var(pfx + "_num", 32, false);
            if (domainMin != INT32_MIN) {
                inoutGuard = bAnd(ctx, inoutGuard,
                                  ctx.make_binary(BVOp::Sge, n32, ctx.make_const(static_cast<uint32_t>(domainMin), 32), 1));
            }
            if (domainMax != INT32_MAX) {
                inoutGuard = bAnd(ctx, inoutGuard,
                                  ctx.make_binary(BVOp::Sle, n32, ctx.make_const(static_cast<uint32_t>(domainMax), 32), 1));
            }
            BVNodeId f64 = ctx.make_unary(BVOp::SiToFp, ctx.make_sext(n32, 32), 64);
            if (!sp.isDynamic) {
                slots.push_back({f64, ctx.make_const(kKindNumber, kKindWidth), zero1});
            } else {
                BVNodeId b1 = ctx.make_var(pfx + "_bool", 1, false);
                BVNodeId k2 = ctx.make_var(pfx + "_kind", kKindWidth, false);
                BVNodeId isNum = ctx.make_binary(BVOp::Eq, k2, ctx.make_const(kKindNumber, kKindWidth), 1);
                BVNodeId isBool = ctx.make_binary(BVOp::Eq, k2, ctx.make_const(kKindBool, kKindWidth), 1);
                BVNodeId v64 = ctx.make_ite(isBool, ctx.make_zext(b1, 63), ctx.make_ite(isNum, f64, zero64));
                slots.push_back({v64, k2, zero1});
            }
        }
    }

BVNodeId RichEnvState::mirWordOf(BVContext& ctx, size_t i) const {
    const auto& s = slots[i];
    return ctx.make_ite(s.isTdz, ctx.make_const(BRONZE_ABI_UNINITIALIZED_BITS, 64),
                        encodeValAsBronzeAbi64(ctx, s.val, s.kind));
}
}  // namespace rich_detail

namespace {

using namespace rich_detail;

constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr uint32_t kMaxRichCallDepth = 4;

void buildRichArgs(BVContext& ctx, size_t nSrc, const CertifiedIlTvOptions& opts,
                   BVNodeId& inoutGuard, std::vector<RichVal>& outIlArgs,
                   std::vector<BVNodeId>& outMirArgs, std::vector<BVNodeId>& outRaw32) {
    std::unordered_map<uint32_t, const CertifiedDynamicParam*> dynMap;
    for (const auto& dp : opts.dynamicParams) dynMap[dp.paramIndex] = &dp;
    BVNodeId zero64 = ctx.make_const(0, 64);
    BVNodeId zero1 = ctx.make_const(0, 1);
    BVNodeId kNum = ctx.make_const(kKindNumber, kKindWidth);
    BVNodeId kBool = ctx.make_const(kKindBool, kKindWidth);
    BVNodeId kUndef = ctx.make_const(kKindNullish, kKindWidth);
    BVNodeId kNull = ctx.make_const(kKindNull, kKindWidth);
    outIlArgs.reserve(nSrc);
    outMirArgs.reserve(nSrc);
    for (size_t i = 0; i < nSrc; ++i) {
        BVNodeId v32 = ctx.make_var("arg_" + std::to_string(i), 32, false);
        outRaw32.push_back(v32);
        if (opts.domainMin != INT32_MIN) {
            inoutGuard = bAnd(ctx, inoutGuard,
                              ctx.make_binary(BVOp::Sge, v32, ctx.make_const(static_cast<uint32_t>(opts.domainMin), 32), 1));
        }
        if (opts.domainMax != INT32_MAX) {
            inoutGuard = bAnd(ctx, inoutGuard,
                              ctx.make_binary(BVOp::Sle, v32, ctx.make_const(static_cast<uint32_t>(opts.domainMax), 32), 1));
        }
        BVNodeId f64 = ctx.make_unary(BVOp::SiToFp, ctx.make_sext(v32, 32), 64);
        auto dit = dynMap.find(static_cast<uint32_t>(i));
        if (dit == dynMap.end()) {
            outIlArgs.push_back({f64, kNum, zero1, 0, false});
            outMirArgs.push_back(f64);
            continue;
        }
        const auto& dp = *dit->second;
        BVNodeId k2 = ctx.make_var("argk_" + std::to_string(i), kKindWidth, false);
        BVNodeId b1 = ctx.make_var("argb_" + std::to_string(i), 1, false);
        BVNodeId allowed = ctx.make_const(0, 1);
        if (dp.allowNumber)    allowed = bOr(ctx, allowed, ctx.make_binary(BVOp::Eq, k2, kNum, 1));
        if (dp.allowBool)      allowed = bOr(ctx, allowed, ctx.make_binary(BVOp::Eq, k2, kBool, 1));
        if (dp.allowUndefined) allowed = bOr(ctx, allowed, ctx.make_binary(BVOp::Eq, k2, kUndef, 1));
        if (dp.allowNull)      allowed = bOr(ctx, allowed, ctx.make_binary(BVOp::Eq, k2, kNull, 1));
        inoutGuard = bAnd(ctx, inoutGuard, allowed);
        BVNodeId isNum = ctx.make_binary(BVOp::Eq, k2, kNum, 1);
        BVNodeId isBool = ctx.make_binary(BVOp::Eq, k2, kBool, 1);
        BVNodeId v64 = ctx.make_ite(isBool, ctx.make_zext(b1, 63), ctx.make_ite(isNum, f64, zero64));
        outIlArgs.push_back({v64, k2, zero1, 0, false});
        outMirArgs.push_back(encodeValAsBronzeAbi64(ctx, v64, k2));
    }
}

void seedMirEnv(BVContext& ctx, const RichEnvState& env, InitMemEnv& initMem) {
    uint32_t maxDepth = 0;
    for (const auto& sp : env.specs) maxDepth = std::max(maxDepth, sp.depth);
    for (uint32_t d = 0; d < maxDepth; ++d) {
        seedConstBytes(ctx, initMem, envAddr(d) + BRONZE_ABI_ENV_PARENT_OFFSET, envAddr(d + 1) | kObjectTagBits, 8);
    }
    for (size_t i = 0; i < env.specs.size(); ++i) {
        seedSymBytes64(ctx, initMem, envSlotAddr(env.specs[i].depth, env.specs[i].index), env.mirWordOf(ctx, i));
    }
}

void checkMirEnvFinalState(BVContext& ctx, const RichEnvState& env, const std::vector<RichSlotState>& expected,
                           const InitMemEnv& initMem, const std::vector<SymStore>& mirStores,
                           BVNodeId& outExtStore, BVNodeId& outEnvDiff) {
    for (const auto& st : mirStores) {
        if (st.is_local_alloca || st.is_synthetic_stack_arg || st.num_bytes == 0) continue;
        const auto& ns = ctx.nodes();
        if (ns[st.guard].op == BVOp::Const && ns[st.guard].imm == 0) continue;
        for (uint32_t b = 0; b < st.num_bytes; ++b) {
            BVNodeId bAddr = (b == 0) ? st.addr : ctx.make_binary(BVOp::Add, st.addr, ctx.make_const(b, 64), 64);
            BVNodeId inAnySlot = ctx.make_const(0, 1);
            for (const auto& sp : env.specs) {
                const uint64_t lo = envSlotAddr(sp.depth, sp.index);
                const uint64_t hi = lo + 8ULL;
                inAnySlot = bOr(ctx, inAnySlot,
                                bAnd(ctx, ctx.make_binary(BVOp::Uge, bAddr, ctx.make_const(lo, 64), 1),
                                     ctx.make_binary(BVOp::Ult, bAddr, ctx.make_const(hi, 64), 1)));
            }
            outExtStore = bOr(ctx, outExtStore, bAnd(ctx, st.guard, bNot(ctx, inAnySlot)));
        }
    }
    for (size_t i = 0; i < env.specs.size(); ++i) {
        const uint64_t sAddr = envSlotAddr(env.specs[i].depth, env.specs[i].index);
        BVNodeId mirWord = readMirWord64(ctx, initMem, mirStores, sAddr);
        const auto& es = expected[i];
        BVNodeId valDiff = abi64DiffFromSym(ctx, es.val, es.kind, mirWord);
        BVNodeId tdzDiff = ctx.make_binary(BVOp::Ne, mirWord, ctx.make_const(BRONZE_ABI_UNINITIALIZED_BITS, 64), 1);
        outEnvDiff = bOr(ctx, outEnvDiff, ctx.make_ite(es.isTdz, tdzDiff, valDiff));
    }
}

struct BuiltRichPassQuery {
    explicit BuiltRichPassQuery(bool raw) : ctx(raw) {}
    BVContext ctx;
    BVNodeId mismatch = 0, truncated = 0;
    BVNodeId ilRetVal = 0, ilRetKind = 0, mirRetVal = 0;
    std::vector<BVNodeId> argVals, argKinds;
    BrassEquivStatus earlyStatus = BrassEquivStatus::ProvenEquivalent;
    std::string earlyDiag;
};

BuiltRichPassQuery buildRichIlPassQuery(const il::Module& bMod, const il::Function& bFn,
                                        const il::Module& aMod, const il::Function& aFn,
                                        const CertifiedIlTvOptions& opts) {
    BuiltRichPassQuery q(opts.rawNoRewrite);
    const size_t nSrc = bFn.callerParamCount();
    if (nSrc != aFn.callerParamCount()) {
        q.earlyStatus = BrassEquivStatus::Counterexample;
        q.earlyDiag = "caller parameter count changed across pass";
        return q;
    }
    std::string err;
    if (!validateRichOptions(opts, nSrc, err) || !checkRichIlFunction(bMod, bFn, opts, err) ||
        !checkRichIlFunction(aMod, aFn, opts, err)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = err;
        return q;
    }
    BVNodeId guard = q.ctx.make_const(1, 1);
    RichEnvState env;
    env.initFromSpecs(q.ctx, opts.envSlots, opts.domainMin, opts.domainMax, guard);
    std::vector<RichVal> ilArgs;
    std::vector<BVNodeId> mirArgs, raw32;
    buildRichArgs(q.ctx, nSrc, opts, guard, ilArgs, mirArgs, raw32);

    RichIlOutcome o1, o2;
    if (!runRichIlSymbolic(q.ctx, bMod, bFn, ilArgs, env, opts, o1, err) ||
        !runRichIlSymbolic(q.ctx, aMod, aFn, ilArgs, env, opts, o2, err)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = err;
        return q;
    }
    BVNodeId threwDiff = q.ctx.make_binary(BVOp::Xor, o1.threw, o2.threw, 1);
    BVNodeId noThrow = bAnd(q.ctx, bNot(q.ctx, o1.threw), bNot(q.ctx, o2.threw));
    BVNodeId bothThrow = bAnd(q.ctx, o1.threw, o2.threw);
    auto valDiff = [&](const RichVal& x, const RichVal& y) {
        BVNodeId tdzD = q.ctx.make_binary(BVOp::Xor, x.isTdzErr, y.isTdzErr, 1);
        BVNodeId kD = q.ctx.make_binary(BVOp::Ne, x.kind, y.kind, 1);
        BVNodeId isNum = q.ctx.make_binary(BVOp::Eq, x.kind, q.ctx.make_const(kKindNumber, kKindWidth), 1);
        BVNodeId isBool = q.ctx.make_binary(BVOp::Eq, x.kind, q.ctx.make_const(kKindBool, kKindWidth), 1);
        BVNodeId numD = floatSameValueDiff(q.ctx, x.val, y.val);
        BVNodeId boolD = q.ctx.make_binary(BVOp::Xor,
                                           q.ctx.make_binary(BVOp::Ne, x.val, q.ctx.make_const(0, 64), 1),
                                           q.ctx.make_binary(BVOp::Ne, y.val, q.ctx.make_const(0, 64), 1), 1);
        BVNodeId pD = q.ctx.make_ite(isNum, numD, q.ctx.make_ite(isBool, boolD, q.ctx.make_const(0, 1)));
        return bOr(q.ctx, tdzD, bAnd(q.ctx, bNot(q.ctx, x.isTdzErr), bOr(q.ctx, kD, pD)));
    };
    BVNodeId retDiff = bAnd(q.ctx, noThrow, valDiff(o1.ret, o2.ret));
    BVNodeId thrDiff = bAnd(q.ctx, bothThrow, valDiff(o1.thrown, o2.thrown));
    BVNodeId envDiff = q.ctx.make_const(0, 1);
    for (size_t i = 0; i < env.specs.size(); ++i) {
        RichSlotState e1{q.ctx.make_ite(o1.threw, o1.throwEnv[i].val, o1.normalEnv[i].val),
                         q.ctx.make_ite(o1.threw, o1.throwEnv[i].kind, o1.normalEnv[i].kind),
                         q.ctx.make_ite(o1.threw, o1.throwEnv[i].isTdz, o1.normalEnv[i].isTdz)};
        RichSlotState e2{q.ctx.make_ite(o2.threw, o2.throwEnv[i].val, o2.normalEnv[i].val),
                         q.ctx.make_ite(o2.threw, o2.throwEnv[i].kind, o2.normalEnv[i].kind),
                         q.ctx.make_ite(o2.threw, o2.throwEnv[i].isTdz, o2.normalEnv[i].isTdz)};
        BVNodeId tD = q.ctx.make_binary(BVOp::Xor, e1.isTdz, e2.isTdz, 1);
        BVNodeId vD = valDiff({e1.val, e1.kind, q.ctx.make_const(0, 1), 0, false},
                              {e2.val, e2.kind, q.ctx.make_const(0, 1), 0, false});
        envDiff = bOr(q.ctx, envDiff, bOr(q.ctx, tD, bAnd(q.ctx, bNot(q.ctx, e1.isTdz), vD)));
    }
    BVNodeId anyTrunc = bOr(q.ctx, o1.exceed, o2.exceed);
    BVNodeId active = bAnd(q.ctx, guard, bNot(q.ctx, anyTrunc));
    q.mismatch = bAnd(q.ctx, active, bOr(q.ctx, threwDiff, bOr(q.ctx, retDiff, bOr(q.ctx, thrDiff, envDiff))));
    q.truncated = bAnd(q.ctx, guard, anyTrunc);
    return q;
}

struct BuiltRichMirQuery {
    explicit BuiltRichMirQuery(bool raw) : ctx(raw) {}
    BVContext ctx;
    BVNodeId guard = 0, slowPath = 0, extStore = 0, envDiff = 0;
    BVNodeId trapDiff = 0, retDiff = 0, thrownDiff = 0, mismatch = 0, truncated = 0;
    BVNodeId ilRetVal = 0, ilRetKind = 0, mirRetVal = 0;
    std::vector<BVNodeId> argVals, argKinds;
    BrassEquivStatus earlyStatus = BrassEquivStatus::ProvenEquivalent;
    std::string earlyDiag;
    std::vector<std::pair<std::string, BVNodeId>> slowSites;
};

BuiltRichMirQuery buildRichIlMirQuery(const il::Module& ilMod, const il::Function& ilFn,
                                      const brass::Function& mirFn, const CertifiedIlTvOptions& opts) {
    BuiltRichMirQuery q(opts.rawNoRewrite);
    const size_t firstSrc = ilFn.firstSourceParam();
    const size_t nSrc = ilFn.callerParamCount();
    std::string err;
    if (!validateRichOptions(opts, nSrc, err) || !checkRichIlFunction(ilMod, ilFn, opts, err)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = err;
        return q;
    }
    if (mirFn.param_count() != ilFn.params.size() || firstSrc + nSrc != ilFn.params.size()) {
        q.earlyStatus = BrassEquivStatus::Counterexample;
        q.earlyDiag = "Bronze IL param count != Brass MIR param count";
        return q;
    }
    q.guard = q.ctx.make_const(1, 1);
    RichEnvState env;
    env.initFromSpecs(q.ctx, opts.envSlots, opts.domainMin, opts.domainMax, q.guard);
    std::vector<RichVal> ilArgs;
    std::vector<BVNodeId> mirSrcArgs, raw32;
    buildRichArgs(q.ctx, nSrc, opts, q.guard, ilArgs, mirSrcArgs, raw32);

    InitMemEnv initMem;
    seedConstBytes(q.ctx, initMem, kMirSymRichTlsBase + BRONZE_TLS_STACK_LIMIT_OFF, 0ULL, 8);
    if (!opts.envSlots.empty()) seedMirEnv(q.ctx, env, initMem);

    std::vector<BVNodeId> mirParams(mirFn.param_count(), 0);
    if (ilFn.needsEnv) {
        const brass::Type et = mirFn.param_type(0);
        if (et != brass::Type::i64() && !et.is_tagged()) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "implicit __env parameter in Brass MIR must be i64/tagged";
            return q;
        }
        mirParams[0] = q.ctx.make_const(envAddr(0) | kObjectTagBits, 64);
    }
    std::unordered_set<uint32_t> dynSet;
    for (const auto& dp : opts.dynamicParams) dynSet.insert(dp.paramIndex);
    for (size_t i = 0; i < nSrc; ++i) {
        if (ilFn.params[firstSrc + i].type == il::Type::Bool && dynSet.count(static_cast<uint32_t>(i)) == 0) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "unboxed Bool source param requires a CertifiedDynamicParam contract";
            return q;
        }
        const brass::Type pt = mirFn.param_type(firstSrc + i);
        if (pt == brass::Type::i32()) mirParams[firstSrc + i] = raw32[i];
        else if (pt == brass::Type::f64() || pt == brass::Type::i64() || pt.is_tagged()) mirParams[firstSrc + i] = mirSrcArgs[i];
        else { q.earlyStatus = BrassEquivStatus::Unsupported; q.earlyDiag = "unsupported MIR param type"; return q; }
    }

    RichIlOutcome ilOut;
    if (!runRichIlSymbolic(q.ctx, ilMod, ilFn, ilArgs, env, opts, ilOut, err)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = err;
        return q;
    }
    q.ilRetVal = ilOut.ret.val;
    q.ilRetKind = ilOut.ret.kind;
    for (const auto& a : ilArgs) {
        q.argVals.push_back(a.val);
        q.argKinds.push_back(a.kind);
    }

    BVNodeId zero1 = q.ctx.make_const(0, 1);
    BVNodeId one1 = q.ctx.make_const(1, 1);
    BVNodeId zero64 = q.ctx.make_const(0, 64);
    q.slowPath = zero1;
    BVNodeId activeCond = one1;
    BVNodeId nestedTrap = zero1, nestedThrown = zero1, nestedIncomplete = zero1, nestedMissingRet = zero1;
    BVNodeId nestedThrownVal = zero64, nestedIsTdz = zero1;
    bool nestedTrunc = false;
    BVNodeId pendingThrows = zero1, pendingThrownVal = zero64;

    const brass::Module* mirMod = mirFn.parent();
    std::unordered_set<std::string> definedNames;
    for (const auto& f : ilMod.functions) {
        if (!f.isExternal && !f.isEntryPoint && !f.name.empty()) definedNames.insert(f.name);
    }
    std::unordered_set<const brass::Function*> activeCalls = {&mirFn};
    uint32_t callDepth = 0;
    std::string callErr;
    EquivOptions eopts;
    eopts.max_sat_conflicts = opts.maxSatConflicts;
    eopts.loop_unroll_bound = opts.loopUnrollBound;

    SymExecRegionConfig rcfg;
    rcfg.forbid_solver_rewrites = true;
    rcfg.model_throw = [&](const brass::Instruction*, BVNodeId& throws, BVNodeId& thrown) {
        throws = pendingThrows;
        thrown = pendingThrownVal;
        pendingThrows = zero1;
        pendingThrownVal = zero64;
    };
    rcfg.model_call_with_mem = [&](const brass::Instruction* call, const std::vector<BVNodeId>& callArgs,
                                   BVNodeId& cond, std::vector<SymStore>& stores,
                                   BVNodeId& scalar, std::vector<BVNodeId>&) -> bool {
        BVNodeId effCond = bAnd(q.ctx, activeCond, cond);
        const bool isInvoke = (call->opcode() == brass::Opcode::invoke);
        const std::string_view sym = call->symbol();
        if (sym == "bronze_env_get_tdz" && !opts.envSlots.empty()) {
            BVNodeId tdzTok = q.ctx.make_const(kMirSymTdzErrToken, 64);
            if (isInvoke) {
                pendingThrows = one1;
                pendingThrownVal = tdzTok;
            } else {
                nestedThrown = bOr(q.ctx, nestedThrown, effCond);
                nestedIsTdz = bOr(q.ctx, nestedIsTdz, effCond);
                nestedThrownVal = q.ctx.make_ite(effCond, tdzTok, nestedThrownVal);
                cond = zero1;
            }
            scalar = q.ctx.make_const(0, 64);
            return true;
        }
        const brass::Function* callee =
            (call->opcode() != brass::Opcode::patchable_call && !sym.empty() &&
             definedNames.count(std::string(sym)) > 0 && mirMod) ? mirMod->get_function(sym) : nullptr;
        if (!callee || callee->blocks().empty()) {
            q.slowPath = bOr(q.ctx, q.slowPath, effCond);
            q.slowSites.emplace_back(std::string(sym), effCond);
            uint32_t rw = call->type().is_void() ? 0u : brass::verify::type_bv_width(call->type());
            scalar = rw > 0 ? q.ctx.make_const(0, rw) : UINT32_MAX;
            if (isInvoke) { pendingThrows = zero1; pendingThrownVal = zero64; }
            return true;
        }
        if (callDepth >= kMaxRichCallDepth || activeCalls.count(callee) > 0 || callArgs.size() != callee->param_count()) {
            callErr = "recursive, too-deep, or mismatched helper call '" + std::string(sym) + "'";
            return false;
        }
        const BVNodeId svActive = activeCond, svNThrown = nestedThrown, svNThrownVal = nestedThrownVal, svNIsTdz = nestedIsTdz;
        activeCond = effCond;
        nestedThrown = zero1; nestedThrownVal = zero64; nestedIsTdz = zero1;
        activeCalls.insert(callee);
        ++callDepth;
        SymExecRegionConfig subCfg = rcfg;
        subCfg.initial_stores = stores;
        subCfg.initial_alloca_addr = brass::verify::kSymAllocaRegionBase + uint64_t(callDepth) * 0x100000ULL;
        const size_t prevStores = stores.size();
        SymExecOutput subOut = brass::verify::symbolically_execute_mir_region(q.ctx, *callee, callArgs, initMem, eopts, subCfg);
        --callDepth;
        activeCalls.erase(callee);
        const BVNodeId subNestedThrown = nestedThrown, subNestedVal = nestedThrownVal, subNestedTdz = nestedIsTdz;
        activeCond = svActive; nestedThrown = svNThrown; nestedThrownVal = svNThrownVal; nestedIsTdz = svNIsTdz;
        if (!subOut.supported || subOut.has_type_error || !subOut.guard_exits.empty()) {
            callErr = "helper MIR symbolic execution unsupported: " + subOut.error_msg;
            return false;
        }
        BVNodeId subCompleted = bOr(q.ctx, subOut.completed, subNestedThrown);
        nestedTrap = bOr(q.ctx, nestedTrap, bAnd(q.ctx, effCond, subOut.trapped));
        nestedIncomplete = bOr(q.ctx, nestedIncomplete, bAnd(q.ctx, effCond, bNot(q.ctx, subCompleted)));
        BVNodeId subAllThrown = bOr(q.ctx, subOut.thrown, subNestedThrown);
        BVNodeId subAllVal = q.ctx.make_ite(subOut.thrown, subOut.thrown_val, subNestedVal);
        BVNodeId subAllTdz = bOr(q.ctx, subNestedTdz,
                                 bAnd(q.ctx, subOut.thrown, q.ctx.make_binary(BVOp::Eq, subOut.thrown_val, q.ctx.make_const(kMirSymTdzErrToken, 64), 1)));
        BVNodeId subNoRet = bAnd(q.ctx, bAnd(q.ctx, bNot(q.ctx, subOut.trapped), bNot(q.ctx, subAllThrown)),
                                 bNot(q.ctx, subOut.returned));
        nestedMissingRet = bOr(q.ctx, nestedMissingRet, bAnd(q.ctx, effCond, subNoRet));
        if (subOut.hit_truncation) nestedTrunc = true;
        for (size_t si = prevStores; si < subOut.stores.size(); ++si) {
            if (subOut.stores[si].is_local_alloca || subOut.stores[si].is_synthetic_stack_arg) continue;
            SymStore g = subOut.stores[si];
            g.guard = bAnd(q.ctx, effCond, g.guard);
            stores.push_back(g);
        }
        if (isInvoke) {
            pendingThrows = subAllThrown;
            pendingThrownVal = subAllVal;
        } else {
            BVNodeId tc = bAnd(q.ctx, effCond, subAllThrown);
            nestedThrown = bOr(q.ctx, nestedThrown, tc);
            nestedIsTdz = bOr(q.ctx, nestedIsTdz, bAnd(q.ctx, effCond, subAllTdz));
            nestedThrownVal = q.ctx.make_ite(tc, subAllVal, nestedThrownVal);
            cond = bAnd(q.ctx, cond, bNot(q.ctx, subAllThrown));
        }
        cond = bAnd(q.ctx, cond, bNot(q.ctx, subOut.trapped));
        if (subOut.hit_truncation) cond = bAnd(q.ctx, cond, subCompleted);
        scalar = callee->return_type().is_void() ? UINT32_MAX : subOut.ret_val;
        return true;
    };

    SymExecOutput mirOut = brass::verify::symbolically_execute_mir_region(q.ctx, mirFn, mirParams, initMem, eopts, rcfg);
    if (!callErr.empty() || !mirOut.supported || mirOut.has_type_error || !mirOut.guard_exits.empty()) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = !callErr.empty() ? callErr : ("Brass MIR symbolic execution unsupported: " + mirOut.error_msg);
        return q;
    }
    BVNodeId mirTrapped = bOr(q.ctx, mirOut.trapped, nestedTrap);
    BVNodeId mirThrown = bOr(q.ctx, mirOut.thrown, nestedThrown);
    BVNodeId mirThrownVal = q.ctx.make_ite(mirOut.thrown, mirOut.thrown_val, nestedThrownVal);
    BVNodeId mirIsTdz = bOr(q.ctx, nestedIsTdz,
                            bAnd(q.ctx, mirOut.thrown, q.ctx.make_binary(BVOp::Eq, mirOut.thrown_val, q.ctx.make_const(kMirSymTdzErrToken, 64), 1)));
    BVNodeId mirAnyThrow = bOr(q.ctx, mirTrapped, mirThrown);
    // `mir_sym_exec` already marks `mirOut.completed` on `throw_`/traps; only
    // plain calls that threw via `model_call_with_mem` (`nestedThrown`) clear
    // the caller's live `cond` before `mir_sym_exec` sees an exit terminator.
    BVNodeId mirCompleted = bAnd(q.ctx, bOr(q.ctx, mirOut.completed, nestedThrown), bNot(q.ctx, nestedIncomplete));
    BVNodeId mirReturned = bAnd(q.ctx, mirOut.returned, bNot(q.ctx, nestedMissingRet));

    q.mirRetVal = mirOut.ret_val;
    q.trapDiff = q.ctx.make_binary(BVOp::Xor, ilOut.threw, mirAnyThrow, 1);
    BVNodeId noThrow = bAnd(q.ctx, bNot(q.ctx, ilOut.threw), bNot(q.ctx, mirAnyThrow));
    BVNodeId bothThrow = bAnd(q.ctx, ilOut.threw, mirAnyThrow);
    BVNodeId mirMissRet = bAnd(q.ctx, noThrow, bNot(q.ctx, mirReturned));

    const brass::Type rty = mirFn.return_type();
    BVNodeId valNe = zero1;
    if (rty == brass::Type::i64() || rty.is_tagged()) {
        BVNodeId tdzD = q.ctx.make_binary(BVOp::Xor, ilOut.ret.isTdzErr,
                                          q.ctx.make_binary(BVOp::Eq, mirOut.ret_val, q.ctx.make_const(kMirSymTdzErrToken, 64), 1), 1);
        valNe = q.ctx.make_ite(ilOut.ret.isTdzErr, tdzD, abi64DiffFromSym(q.ctx, ilOut.ret.val, ilOut.ret.kind, mirOut.ret_val));
    } else if (rty == brass::Type::f64()) {
        valNe = bOr(q.ctx, ilOut.ret.isTdzErr,
                    bOr(q.ctx, q.ctx.make_binary(BVOp::Ne, ilOut.ret.kind, q.ctx.make_const(kKindNumber, kKindWidth), 1),
                        floatSameValueDiff(q.ctx, ilOut.ret.val, mirOut.ret_val)));
    } else if (rty == brass::Type::i32()) {
        if (ilFn.returnType == il::Type::Bool) {
            valNe = bOr(q.ctx, ilOut.ret.isTdzErr,
                        bOr(q.ctx, q.ctx.make_binary(BVOp::Ne, ilOut.ret.kind, q.ctx.make_const(kKindBool, kKindWidth), 1),
                            q.ctx.make_binary(BVOp::Xor,
                                              q.ctx.make_binary(BVOp::Ne, ilOut.ret.val, q.ctx.make_const(0, 64), 1),
                                              q.ctx.make_binary(BVOp::Ne, mirOut.ret_val, q.ctx.make_const(0, 32), 1), 1)));
        } else {
            BVNodeId mirF = q.ctx.make_unary(BVOp::SiToFp, q.ctx.make_sext(mirOut.ret_val, 32), 64);
            valNe = bOr(q.ctx, ilOut.ret.isTdzErr,
                        bOr(q.ctx, q.ctx.make_binary(BVOp::Ne, ilOut.ret.kind, q.ctx.make_const(kKindNumber, kKindWidth), 1),
                            floatSameValueDiff(q.ctx, ilOut.ret.val, mirF)));
        }
    } else if (rty.is_void()) {
        valNe = bOr(q.ctx, ilOut.ret.isTdzErr,
                    q.ctx.make_binary(BVOp::Ne, ilOut.ret.kind, q.ctx.make_const(kKindNullish, kKindWidth), 1));
    } else {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "unsupported MIR return type in rich certified TV";
        return q;
    }
    q.retDiff = bOr(q.ctx, mirMissRet, bAnd(q.ctx, bAnd(q.ctx, noThrow, mirReturned), valNe));
    BVNodeId thrTdzDiff = q.ctx.make_binary(BVOp::Xor, ilOut.thrown.isTdzErr, mirIsTdz, 1);
    BVNodeId thrValNe = abi64DiffFromSym(q.ctx, ilOut.thrown.val, ilOut.thrown.kind, mirThrownVal);
    q.thrownDiff = bAnd(q.ctx, bothThrow, bOr(q.ctx, mirTrapped, bOr(q.ctx, thrTdzDiff,
                                                                     bAnd(q.ctx, bNot(q.ctx, ilOut.thrown.isTdzErr), thrValNe))));

    q.extStore = zero1;
    q.envDiff = zero1;
    if (!opts.envSlots.empty()) {
        std::vector<RichSlotState> expectedEnv(env.specs.size());
        for (size_t i = 0; i < env.specs.size(); ++i) {
            expectedEnv[i].val = q.ctx.make_ite(ilOut.threw, ilOut.throwEnv[i].val, ilOut.normalEnv[i].val);
            expectedEnv[i].kind = q.ctx.make_ite(ilOut.threw, ilOut.throwEnv[i].kind, ilOut.normalEnv[i].kind);
            expectedEnv[i].isTdz = q.ctx.make_ite(ilOut.threw, ilOut.throwEnv[i].isTdz, ilOut.normalEnv[i].isTdz);
        }
        checkMirEnvFinalState(q.ctx, env, expectedEnv, initMem, mirOut.stores, q.extStore, q.envDiff);
    } else {
        for (const auto& s : mirOut.stores) {
            if (!s.is_local_alloca && !s.is_synthetic_stack_arg) q.extStore = bOr(q.ctx, q.extStore, s.guard);
        }
    }
    BVNodeId anyTrunc = bOr(q.ctx, ilOut.exceed, bNot(q.ctx, mirCompleted));
    const bool mirTrunc = mirOut.hit_truncation || nestedTrunc;
    const bool ilMayEx = !(q.ctx.nodes()[ilOut.exceed].op == BVOp::Const && q.ctx.nodes()[ilOut.exceed].imm == 0);
    BVNodeId mmTrunc = mirTrunc ? anyTrunc : (ilMayEx ? ilOut.exceed : zero1);
    BVNodeId active = bAnd(q.ctx, q.guard, bNot(q.ctx, mmTrunc));
    BVNodeId noSlow = bNot(q.ctx, q.slowPath);
    BVNodeId anyDiff = bOr(q.ctx, q.trapDiff, bOr(q.ctx, q.retDiff, bOr(q.ctx, q.thrownDiff, q.envDiff)));
    q.mismatch = bAnd(q.ctx, bAnd(q.ctx, active, noSlow), anyDiff);
    q.truncated = bAnd(q.ctx, q.guard, anyTrunc);
    return q;
}

std::vector<ExpectedVcItem> buildRichMirVcs(BuiltRichMirQuery& q) {
    BVNodeId slowInDom = bAnd(q.ctx, q.guard, q.slowPath);
    BVNodeId extInDom = bAnd(q.ctx, q.guard, q.extStore);
    std::vector<ExpectedVcItem> vcs = {{"il_mir_mismatch", q.mismatch, true}};
    if (!(q.ctx.nodes()[slowInDom].op == BVOp::Const && q.ctx.nodes()[slowInDom].imm == 0))
        vcs.push_back({"il_mir_no_slow_path", slowInDom, false});
    if (!(q.ctx.nodes()[extInDom].op == BVOp::Const && q.ctx.nodes()[extInDom].imm == 0))
        vcs.push_back({"il_mir_no_external_store", extInDom, false});
    if (!(q.ctx.nodes()[q.truncated].op == BVOp::Const && q.ctx.nodes()[q.truncated].imm == 0))
        vcs.push_back({"il_mir_no_truncation", q.truncated, false});
    return vcs;
}

std::vector<ExpectedVcItem> buildRichPassVcs(const BuiltRichPassQuery& q) {
    std::vector<ExpectedVcItem> vcs = {{"il_pass_mismatch", q.mismatch, true}};
    if (!(q.ctx.nodes()[q.truncated].op == BVOp::Const && q.ctx.nodes()[q.truncated].imm == 0))
        vcs.push_back({"il_pass_no_truncation", q.truncated, false});
    return vcs;
}

}  // namespace

CertifiedMirEquivResult proveRichIlPassEquivCertified(
    const il::Module& beforeMod, const il::Function& beforeFn,
    const il::Module& afterMod, const il::Function& afterFn,
    const CertifiedIlTvOptions& opts) {
    BuiltRichPassQuery q = buildRichIlPassQuery(beforeMod, beforeFn, afterMod, afterFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        CertifiedMirEquivResult out;
        out.constructed_without_rewrites = opts.rawNoRewrite;
        out.equiv = EquivResult{q.earlyStatus, {}, q.earlyDiag};
        return out;
    }
    return solve_vc_list_certified_result(
        q.ctx, buildRichPassVcs(q),
        "Rich Bronze IL pass TV for @" + (beforeFn.displayName.empty() ? beforeFn.name : beforeFn.displayName),
        toBrassCertOpts(opts),
        [&](const std::vector<uint64_t>&) { return "Rich Bronze IL pass counterexample"; });
}

bool verifyRichIlPassCertificate(
    const il::Module& beforeMod, const il::Function& beforeFn,
    const il::Module& afterMod, const il::Function& afterFn,
    const CertifiedMirEquivResult& cert, const CertifiedIlTvOptions& opts, std::string* errOut) {
    BuiltRichPassQuery q = buildRichIlPassQuery(beforeMod, beforeFn, afterMod, afterFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) return fail_cert(errOut, q.earlyDiag);
    return verify_vc_list_result_zero_sat(
        q.ctx, buildRichPassVcs(q),
        "Rich Bronze IL pass TV for @" + (beforeFn.displayName.empty() ? beforeFn.name : beforeFn.displayName),
        cert, toBrassCertOpts(opts), errOut);
}

CertifiedMirEquivResult proveRichIlToBrassMirEquivCertified(
    const il::Module& ilMod, const il::Function& ilFn,
    const brass::Function& mirFn, const CertifiedIlTvOptions& opts) {
    BuiltRichMirQuery q = buildRichIlMirQuery(ilMod, ilFn, mirFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        CertifiedMirEquivResult out;
        out.constructed_without_rewrites = opts.rawNoRewrite;
        out.equiv = EquivResult{q.earlyStatus, {}, q.earlyDiag};
        return out;
    }
    return solve_vc_list_certified_result(
        q.ctx, buildRichMirVcs(q),
        "Rich Bronze IL == Brass MIR TV for @" + (ilFn.displayName.empty() ? ilFn.name : ilFn.displayName),
        toBrassCertOpts(opts),
        [&](const std::vector<uint64_t>& model) {
            std::ostringstream d;
            d << "Rich Bronze IL != Brass MIR counterexample (trap_diff=" << q.ctx.eval_concrete(q.trapDiff, model)
              << ", ret_diff=" << q.ctx.eval_concrete(q.retDiff, model)
              << ", thrown_diff=" << q.ctx.eval_concrete(q.thrownDiff, model)
              << ", env_diff=" << q.ctx.eval_concrete(q.envDiff, model)
              << ", slow_path=" << q.ctx.eval_concrete(q.slowPath, model);
            for (const auto& [sym, sc] : q.slowSites) {
                if (q.ctx.eval_concrete(sc, model) != 0) { d << ", slow_call=@" << sym; break; }
            }
            d << ", il_ret=0x" << std::hex << q.ctx.eval_concrete(q.ilRetVal, model)
              << ", il_k=" << std::dec << q.ctx.eval_concrete(q.ilRetKind, model)
              << ", mir_ret=0x" << std::hex << q.ctx.eval_concrete(q.mirRetVal, model) << std::dec;
            for (size_t i = 0; i < q.argVals.size(); ++i) {
                d << ", a" << i << "=(k=" << q.ctx.eval_concrete(q.argKinds[i], model)
                  << ",v=0x" << std::hex << q.ctx.eval_concrete(q.argVals[i], model) << std::dec << ")";
            }
            d << ")";
            return d.str();
        });
}

bool verifyRichIlToBrassMirCertificate(
    const il::Module& ilMod, const il::Function& ilFn,
    const brass::Function& mirFn, const CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts, std::string* errOut) {
    BuiltRichMirQuery q = buildRichIlMirQuery(ilMod, ilFn, mirFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) return fail_cert(errOut, q.earlyDiag);
    return verify_vc_list_result_zero_sat(
        q.ctx, buildRichMirVcs(q),
        "Rich Bronze IL == Brass MIR TV for @" + (ilFn.displayName.empty() ? ilFn.name : ilFn.displayName),
        cert, toBrassCertOpts(opts), errOut);
}

}  // namespace bronze::check
