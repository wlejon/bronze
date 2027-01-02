#include "check/prove_il_mir_equiv.h"
#include "check/prove_il_mir_rich.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"
#include "abi/bronze_abi_tls.h"
#include "check/big_stack.h"
#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"
#include "check/prove_typed_array.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/mir/types.hpp>
#include <verify/certified_vc_internal.hpp>
#include <verify/mir_sym_exec.hpp>

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bronze::check {

namespace {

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
using brass::verify::certified_vc_detail::ExpectedVcItem;
using brass::verify::certified_vc_detail::fail_cert;
using brass::verify::certified_vc_detail::solve_vc_list_certified_result;
using brass::verify::certified_vc_detail::verify_vc_list_result_zero_sat;

constexpr uint64_t kMirSymTlsBase = 0x7FFE000000000000ULL;

CertifiedMirEquivOptions toBrassCertOpts(const CertifiedIlTvOptions& opts) {
    CertifiedMirEquivOptions c;
    c.raw_no_rewrite = opts.rawNoRewrite;
    c.prefer_lrat_only = opts.preferLratOnly;
    c.retain_sat_proof = opts.retainSatProof;
    c.equiv_opts.max_sat_conflicts = opts.maxSatConflicts;
    c.equiv_opts.loop_unroll_bound = opts.loopUnrollBound;
    return c;
}

bool mirUsesImplicitParams(const brass::Function& mirFn, size_t firstSrc) {
    if (firstSrc == 0 || !mirFn.entry_block()) return false;
    const brass::BasicBlock* entry = mirFn.entry_block();
    std::unordered_set<const brass::Value*> implicitVals;
    for (size_t p = 0; p < firstSrc && p < entry->param_count(); ++p) {
        implicitVals.insert(entry->param(p));
    }
    auto anyImplicit = [&](const std::vector<brass::Value*>& args) {
        for (const brass::Value* a : args) {
            if (implicitVals.count(a) > 0) return true;
        }
        return false;
    };
    for (const auto& bbp : mirFn.blocks()) {
        for (const brass::Instruction* ins = bbp->head(); ins; ins = ins->next()) {
            for (size_t oi = 0; oi < ins->operand_count(); ++oi) {
                if (implicitVals.count(ins->operand(oi)) > 0) return true;
            }
            if (anyImplicit(ins->branch_target().args) ||
                anyImplicit(ins->true_target().args) ||
                anyImplicit(ins->false_target().args)) {
                return true;
            }
            for (const auto& sc : ins->switch_cases()) {
                if (anyImplicit(sc.target.args)) return true;
            }
        }
    }
    return false;
}

bool runPurePrimitiveIlSymbolic(
    BVContext& ctx, const il::Module& mod, const il::Function& fn,
    const std::vector<BVNodeId>& argNodes, bool strictJs32Bitwise,
    SymbolicHeapTable& heapTable,
    BVNodeId& outRet, BVNodeId& outKind, BVNodeId& outThrew, BVNodeId& outExceed,
    std::string& reasonOut) {

    SymEvalOutcome evalOut;
    runOnStack(kSymbolicEvalStack, [&] {
        SymbolicIlBuilder builder(ctx, mod, strictJs32Bitwise, &heapTable);
        evalOut = builder.evalFunction(fn, argNodes);
        builder.dropUnchangedModuleFields(evalOut.finalHeap);
    });
    if (!evalOut.supported || !evalOut.hasReturn) {
        reasonOut = evalOut.unsupportedReason.empty() ? "IL symbolic evaluation failed" : evalOut.unsupportedReason;
        return false;
    }
    if (!evalOut.returnObjPath.empty() || evalOut.returnFuncRef != UINT32_MAX ||
        evalOut.returnCtorOf != UINT32_MAX || !evalOut.returnGlobalRef.empty() ||
        !evalOut.returnArray.empty()) {
        reasonOut = "non-primitive return value (object/string/array/function/global) unsupported in certified TV";
        return false;
    }
    if (evalOut.finalHeap.world != evalOut.finalHeap.startWorld || !heapTable.opaqueCallNames().empty()) {
        reasonOut = "external side-effect calls unsupported in certified TV";
        return false;
    }
    if (!evalOut.finalHeap.writes.empty() || !evalOut.finalHeap.symArrays.empty() ||
        !heapTable.varNodes().empty() || heapTable.usedBoundedArrayLen() || heapTable.usedBoundedStringLen()) {
        reasonOut = "heap/bounded-sequence accesses unsupported in pure-BV certified TV";
        return false;
    }
    outRet = evalOut.returnVal;
    outThrew = (evalOut.threwNode != 0) ? evalOut.threwNode : ctx.make_const(0, 1);
    outExceed = (evalOut.exceededBoundNode != 0) ? evalOut.exceededBoundNode : ctx.make_const(0, 1);
    outKind = (evalOut.returnKind != kNoKind) ? evalOut.returnKind : ctx.make_const(kKindNumber, kKindWidth);
    return true;
}

BVNodeId buildDomainGuard(BVContext& ctx, const std::vector<BVNodeId>& raw32Vars,
                          int32_t domainMin, int32_t domainMax) {
    BVNodeId guard = ctx.make_const(1, 1);
    if (domainMin == INT32_MIN && domainMax == INT32_MAX) return guard;
    BVNodeId lo = ctx.make_const(static_cast<uint32_t>(domainMin), 32);
    BVNodeId hi = ctx.make_const(static_cast<uint32_t>(domainMax), 32);
    for (BVNodeId v : raw32Vars) {
        if (domainMin != INT32_MIN) {
            guard = ctx.make_binary(BVOp::And, guard, ctx.make_binary(BVOp::Sge, v, lo, 1), 1);
        }
        if (domainMax != INT32_MAX) {
            guard = ctx.make_binary(BVOp::And, guard, ctx.make_binary(BVOp::Sle, v, hi, 1), 1);
        }
    }
    return guard;
}

BVNodeId isF64NaN(BVContext& ctx, BVNodeId f) {
    return ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::FEq, f, f, 1), 1);
}

// JS Boolean(x) truthiness: in float mode, false iff NaN, +0.0, or -0.0.
BVNodeId jsBoolTruth(BVContext& ctx, BVNodeId v, bool floatMode) {
    if (!floatMode) {
        return ctx.make_binary(BVOp::Ne, v, ctx.make_const(0, 64), 1);
    }
    BVNodeId notNan = ctx.make_binary(BVOp::FEq, v, v, 1);
    BVNodeId notZero = ctx.make_binary(BVOp::FNe, v, ctx.make_const(0, 64), 1);
    return ctx.make_binary(BVOp::And, notNan, notZero, 1);
}

// ECMA-262 SameValue numeric inequality: equal iff same bits (distinguishing
// -0.0 from +0.0), or both NaN.
BVNodeId floatValuesDifferSameValue(BVContext& ctx, BVNodeId a, BVNodeId b) {
    BVNodeId bothNan = ctx.make_binary(BVOp::And, isF64NaN(ctx, a), isF64NaN(ctx, b), 1);
    BVNodeId ne = ctx.make_binary(BVOp::Ne, a, b, 1);
    return ctx.make_binary(BVOp::And, ne, ctx.make_unary(BVOp::Not, bothNan, 1), 1);
}

// Encode a Bronze IL symbolic return `(retVal, retKind)` into the exact 64-bit
// NaN-boxed Bronze ABI bit representation produced by `il2mir`.
BVNodeId encodeIlReturnAsBronzeAbi64(BVContext& ctx, BVNodeId ilRet, BVNodeId ilKind, bool ilFloatMode) {
    BVNodeId asNum64 = ilFloatMode ? ilRet : ctx.make_unary(BVOp::SiToFp, ilRet, 64);
    BVNodeId isBool = ctx.make_binary(BVOp::Eq, ilKind, ctx.make_const(kKindBool, kKindWidth), 1);
    BVNodeId isUndef = ctx.make_binary(BVOp::Eq, ilKind, ctx.make_const(kKindNullish, kKindWidth), 1);
    BVNodeId isNull = ctx.make_binary(BVOp::Eq, ilKind, ctx.make_const(kKindNull, kKindWidth), 1);

    BVNodeId asBool64 = ctx.make_ite(
        jsBoolTruth(ctx, ilRet, ilFloatMode),
        ctx.make_const(BRONZE_ABI_TRUE_BITS, 64),
        ctx.make_const(BRONZE_ABI_FALSE_BITS, 64));

    BVNodeId r = ctx.make_ite(isBool, asBool64, asNum64);
    r = ctx.make_ite(isUndef, ctx.make_const(BRONZE_ABI_UNDEFINED_BITS, 64), r);
    r = ctx.make_ite(isNull, ctx.make_const(BRONZE_ABI_NULL_BITS, 64), r);
    return r;
}

struct BuiltIlPassQuery {
    explicit BuiltIlPassQuery(bool rawNoRewrite) : ctx(rawNoRewrite) {}
    BVContext ctx;
    std::vector<BVNodeId> raw32Vars;
    BVNodeId domainGuard = 0;
    BVNodeId oldRet = 0, oldKind = 0, oldThrew = 0, oldExceed = 0;
    BVNodeId newRet = 0, newKind = 0, newThrew = 0, newExceed = 0;
    BVNodeId taBoundsViol = 0, taValRangeViol = 0, taBufDiff = 0;
    BVNodeId threwDiff = 0, kindDiff = 0, valDiff = 0, mismatch = 0, truncated = 0;
    BrassEquivStatus earlyStatus = BrassEquivStatus::ProvenEquivalent;
    std::string earlyDiag;
};

BuiltIlPassQuery buildIlPassQuery(
    const il::Module& beforeMod, const il::Function& beforeFn,
    const il::Module& afterMod, const il::Function& afterFn,
    const CertifiedIlTvOptions& opts) {

    BuiltIlPassQuery q(opts.rawNoRewrite);
    if (opts.domainMin > opts.domainMax) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "invalid input domain: domainMin > domainMax";
        return q;
    }
    const size_t nBefore = beforeFn.callerParamCount();
    const size_t nAfter = afterFn.callerParamCount();
    if (nBefore != nAfter) {
        q.earlyStatus = BrassEquivStatus::Counterexample;
        q.earlyDiag = "Bronze IL function caller parameter count changed across pass (" +
                      std::to_string(nBefore) + " vs " + std::to_string(nAfter) + ")";
        return q;
    }
    std::string preReason;
    if (!validateTypedArrayParams(opts, nBefore, preReason)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = preReason;
        return q;
    }
    const bool hasTa = !opts.typedArrayParams.empty();
    if (hasTa) {
        if (!checkTypedArrayIlFunction(beforeMod, beforeFn, opts.typedArrayParams, true, preReason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "pre-pass " + preReason;
            return q;
        }
        if (!checkTypedArrayIlFunction(afterMod, afterFn, opts.typedArrayParams, true, preReason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "post-pass " + preReason;
            return q;
        }
    } else {
        if (!checkPureIlForTv(beforeMod, beforeFn, opts.floatMode, true, preReason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "pre-pass " + preReason;
            return q;
        }
        if (!checkPureIlForTv(afterMod, afterFn, opts.floatMode, true, preReason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "post-pass " + preReason;
            return q;
        }
    }

    CertifiedTaState initTa;
    if (hasTa) initTa.initFromSpecs(q.ctx, opts.typedArrayParams);

    std::vector<BVNodeId> argNodes;
    argNodes.reserve(nBefore);
    q.raw32Vars.reserve(nBefore);
    for (size_t i = 0; i < nBefore; ++i) {
        if (hasTa && initTa.findByParam(static_cast<uint32_t>(i)) != nullptr) {
            argNodes.push_back(q.ctx.make_const(0, 64));
            continue;
        }
        BVNodeId v32 = q.ctx.make_var("arg_" + std::to_string(i), 32, false);
        q.raw32Vars.push_back(v32);
        BVNodeId s64 = q.ctx.make_sext(v32, 32);
        argNodes.push_back(opts.floatMode ? q.ctx.make_unary(BVOp::SiToFp, s64, 64) : s64);
    }
    q.domainGuard = buildDomainGuard(q.ctx, q.raw32Vars, opts.domainMin, opts.domainMax);

    std::string reason;
    q.taBoundsViol = q.ctx.make_const(0, 1);
    q.taValRangeViol = q.ctx.make_const(0, 1);
    q.taBufDiff = q.ctx.make_const(0, 1);
    if (hasTa) {
        CertifiedTaState oldTa, newTa;
        if (!runTypedArrayIlSymbolic(q.ctx, beforeMod, beforeFn, argNodes, initTa, opts,
                                     q.oldRet, q.oldKind, q.oldThrew, q.oldExceed, oldTa, reason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "pre-pass TypedArray IL symbolic execution unsupported: " + reason;
            return q;
        }
        if (!runTypedArrayIlSymbolic(q.ctx, afterMod, afterFn, argNodes, initTa, opts,
                                     q.newRet, q.newKind, q.newThrew, q.newExceed, newTa, reason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "post-pass TypedArray IL symbolic execution unsupported: " + reason;
            return q;
        }
        q.taBoundsViol = q.ctx.make_binary(BVOp::Or, oldTa.oob, newTa.oob, 1);
        q.taValRangeViol = q.ctx.make_binary(BVOp::Or, oldTa.badVal, newTa.badVal, 1);
        q.taBufDiff = buildTaBuffersDiff(q.ctx, oldTa, newTa);
    } else {
        SymbolicHeapTable beforeHeap(q.ctx);
        beforeHeap.setFloatMode(opts.floatMode);
        beforeHeap.setNumericParams(true);
        beforeHeap.setDomainBounds(opts.domainMin, opts.domainMax);

        SymbolicHeapTable afterHeap(q.ctx);
        afterHeap.setFloatMode(opts.floatMode);
        afterHeap.setNumericParams(true);
        afterHeap.setDomainBounds(opts.domainMin, opts.domainMax);

        if (!runPurePrimitiveIlSymbolic(q.ctx, beforeMod, beforeFn, argNodes, opts.strictJs32Bitwise,
                                        beforeHeap, q.oldRet, q.oldKind, q.oldThrew, q.oldExceed, reason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "pre-pass IL symbolic execution unsupported: " + reason;
            return q;
        }
        if (!runPurePrimitiveIlSymbolic(q.ctx, afterMod, afterFn, argNodes, opts.strictJs32Bitwise,
                                        afterHeap, q.newRet, q.newKind, q.newThrew, q.newExceed, reason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "post-pass IL symbolic execution unsupported: " + reason;
            return q;
        }
    }

    q.threwDiff = q.ctx.make_binary(BVOp::Xor, q.oldThrew, q.newThrew, 1);
    BVNodeId noThrow = q.ctx.make_binary(
        BVOp::And, q.ctx.make_unary(BVOp::Not, q.oldThrew, 1),
        q.ctx.make_unary(BVOp::Not, q.newThrew, 1), 1);
    q.kindDiff = q.ctx.make_binary(BVOp::And, noThrow, q.ctx.make_binary(BVOp::Ne, q.oldKind, q.newKind, 1), 1);

    BVNodeId sameKind = q.ctx.make_binary(BVOp::Eq, q.oldKind, q.newKind, 1);
    BVNodeId isNum = q.ctx.make_binary(BVOp::Eq, q.oldKind, q.ctx.make_const(kKindNumber, kKindWidth), 1);
    BVNodeId isBool = q.ctx.make_binary(BVOp::Eq, q.oldKind, q.ctx.make_const(kKindBool, kKindWidth), 1);

    BVNodeId numDiff = opts.floatMode
        ? floatValuesDifferSameValue(q.ctx, q.oldRet, q.newRet)
        : q.ctx.make_binary(BVOp::Ne, q.oldRet, q.newRet, 1);
    BVNodeId boolDiff = q.ctx.make_binary(
        BVOp::Xor, jsBoolTruth(q.ctx, q.oldRet, opts.floatMode), jsBoolTruth(q.ctx, q.newRet, opts.floatMode), 1);

    BVNodeId payloadDiff = q.ctx.make_binary(
        BVOp::Or, q.ctx.make_binary(BVOp::And, isNum, numDiff, 1),
        q.ctx.make_binary(BVOp::And, isBool, boolDiff, 1), 1);
    q.valDiff = q.ctx.make_binary(BVOp::And, q.ctx.make_binary(BVOp::And, noThrow, sameKind, 1), payloadDiff, 1);

    BVNodeId anyTrunc = q.ctx.make_binary(BVOp::Or, q.oldExceed, q.newExceed, 1);
    BVNodeId noTrunc = q.ctx.make_unary(BVOp::Not, anyTrunc, 1);
    BVNodeId noTaViol = q.ctx.make_unary(
        BVOp::Not, q.ctx.make_binary(BVOp::Or, q.taBoundsViol, q.taValRangeViol, 1), 1);
    BVNodeId taDiffNoThrow = q.ctx.make_binary(BVOp::And, noThrow, q.taBufDiff, 1);
    BVNodeId rawMismatch = q.ctx.make_binary(
        BVOp::Or, q.threwDiff,
        q.ctx.make_binary(BVOp::Or, q.kindDiff, q.ctx.make_binary(BVOp::Or, q.valDiff, taDiffNoThrow, 1), 1), 1);
    BVNodeId activeDom = q.ctx.make_binary(BVOp::And, q.domainGuard, noTrunc, 1);
    q.taBoundsViol = q.ctx.make_binary(BVOp::And, activeDom, q.taBoundsViol, 1);
    q.taValRangeViol = q.ctx.make_binary(BVOp::And, activeDom, q.taValRangeViol, 1);
    q.mismatch = q.ctx.make_binary(BVOp::And, q.ctx.make_binary(BVOp::And, activeDom, noTaViol, 1), rawMismatch, 1);
    q.truncated = q.ctx.make_binary(BVOp::And, q.domainGuard, anyTrunc, 1);
    return q;
}

std::vector<ExpectedVcItem> buildIlPassVcs(const BuiltIlPassQuery& q) {
    std::vector<ExpectedVcItem> vcs = {{"il_pass_mismatch", q.mismatch, true}};
    const bool noTaViolConst = q.ctx.nodes()[q.taBoundsViol].op == BVOp::Const && q.ctx.nodes()[q.taBoundsViol].imm == 0;
    if (!noTaViolConst) vcs.push_back({"il_pass_ta_bounds", q.taBoundsViol, true});
    const bool noTaValRangeConst =
        q.ctx.nodes()[q.taValRangeViol].op == BVOp::Const && q.ctx.nodes()[q.taValRangeViol].imm == 0;
    if (!noTaValRangeConst) vcs.push_back({"il_pass_ta_value_range", q.taValRangeViol, false});
    const bool notTrunc = q.ctx.nodes()[q.truncated].op == BVOp::Const && q.ctx.nodes()[q.truncated].imm == 0;
    if (!notTrunc) vcs.push_back({"il_pass_no_truncation", q.truncated, false});
    return vcs;
}

std::string formatIlPassCex(const il::Function& fn, const BuiltIlPassQuery& q, const std::vector<uint64_t>& model) {
    std::ostringstream d;
    d << "Bronze IL pass counterexample in @" << (fn.displayName.empty() ? fn.name : fn.displayName)
      << " (threw_diff=" << q.ctx.eval_concrete(q.threwDiff, model)
      << ", kind_diff=" << q.ctx.eval_concrete(q.kindDiff, model)
      << ", val_diff=" << q.ctx.eval_concrete(q.valDiff, model)
      << ", args=[";
    for (size_t i = 0; i < q.raw32Vars.size(); ++i) {
        if (i) d << ", ";
        d << static_cast<int32_t>(q.ctx.eval_concrete(q.raw32Vars[i], model));
    }
    d << "])";
    return d.str();
}

struct BuiltIlMirQuery {
    explicit BuiltIlMirQuery(bool rawNoRewrite) : ctx(rawNoRewrite) {}
    BVContext ctx;
    std::vector<BVNodeId> raw32Vars;
    BVNodeId domainGuard = 0;
    BVNodeId ilRet = 0, ilKind = 0, ilThrew = 0, ilExceed = 0;
    SymExecOutput mirOut;
    BVNodeId slowPathReached = 0;
    std::vector<std::pair<std::string, BVNodeId>> slowCallSites;
    BVNodeId externalStoreReached = 0;
    BVNodeId taBoundsViol = 0, taValRangeViol = 0, taBufDiff = 0;
    BVNodeId trapDiff = 0, retDiff = 0, mismatch = 0, truncated = 0;
    BrassEquivStatus earlyStatus = BrassEquivStatus::ProvenEquivalent;
    std::string earlyDiag;
};

BuiltIlMirQuery buildIlToBrassMirQuery(
    const il::Module& ilMod, const il::Function& ilFn,
    const brass::Function& mirFn, const CertifiedIlTvOptions& opts) {

    BuiltIlMirQuery q(opts.rawNoRewrite);
    if (!opts.floatMode) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "Bronze IL == Brass MIR lowering TV requires floatMode = true";
        return q;
    }
    if (opts.domainMin > opts.domainMax) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "invalid input domain: domainMin > domainMax";
        return q;
    }
    // A coroutine body's MIR is entered by the coroutine's own convention, not
    // its IL's parameters, and it completes a promise or iterator, not a return.
    if (ilFn.isCoroutineBody()) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "coroutine bodies unsupported in certified IL == MIR TV";
        return q;
    }
    const size_t firstSrc = ilFn.firstSourceParam();
    const size_t nSrc = ilFn.callerParamCount();
    std::string preReason;
    if (!validateTypedArrayParams(opts, nSrc, preReason)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = preReason;
        return q;
    }
    const bool hasTa = !opts.typedArrayParams.empty();
    if (hasTa) {
        if (!checkTypedArrayIlFunction(ilMod, ilFn, opts.typedArrayParams, false, preReason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = preReason;
            return q;
        }
    } else {
        if (!checkPureIlForTv(ilMod, ilFn, true, false, preReason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = preReason;
            return q;
        }
    }
    if (mirFn.param_count() != ilFn.params.size() || firstSrc + nSrc != ilFn.params.size()) {
        q.earlyStatus = BrassEquivStatus::Counterexample;
        q.earlyDiag = "Bronze IL param count (" + std::to_string(ilFn.params.size()) +
                      ") != Brass MIR param count (" + std::to_string(mirFn.param_count()) + ")";
        return q;
    }
    if (mirUsesImplicitParams(mirFn, firstSrc)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "Brass MIR reads implicit env/this parameter unsupported in certified IL == MIR TV";
        return q;
    }

    InitMemEnv initMem;
    // Seed TLS stack-limit word = 0 so `il2mir`'s prologue check (`sp < tls->stack_limit`)
    // evaluates to false during normal non-overflow execution.
    const uint64_t limitAddr = kMirSymTlsBase + static_cast<uint64_t>(BRONZE_TLS_STACK_LIMIT_OFF);
    for (uint32_t b = 0; b < 8; ++b) {
        BVNodeId ba = q.ctx.make_const(limitAddr + b, 64);
        BVNodeId z8 = q.ctx.make_const(0, 8);
        initMem.bytes.push_back({ba, z8, z8, {{}, limitAddr + b}});
    }

    CertifiedTaState initTa;
    std::vector<BVNodeId> boxedTaParams;
    if (hasTa) {
        initTa.initFromSpecs(q.ctx, opts.typedArrayParams);
        boxedTaParams = seedMirTypedArrayEnv(q.ctx, initTa, initMem);
    }

    std::vector<BVNodeId> ilArgNodes;
    std::vector<BVNodeId> mirParamVars(mirFn.param_count(), 0);
    ilArgNodes.reserve(nSrc);
    q.raw32Vars.reserve(nSrc);

    for (size_t p = 0; p < firstSrc && p < mirFn.param_count(); ++p) {
        const brass::Type pt = mirFn.param_type(p);
        uint32_t pw = brass::verify::type_bv_width(pt);
        if (pw == 0) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "Unsupported implicit Brass MIR parameter type";
            return q;
        }
        mirParamVars[p] = q.ctx.make_const(pw == 64 ? BRONZE_ABI_UNDEFINED_BITS : 0ULL, pw);
    }

    for (size_t i = 0; i < nSrc; ++i) {
        const size_t pIdx = firstSrc + i;
        const brass::Type pt = mirFn.param_type(pIdx);
        size_t taSlot = 0;
        if (hasTa && initTa.findByParam(static_cast<uint32_t>(i), &taSlot) != nullptr) {
            if (pt != brass::Type::i64() && !pt.is_tagged()) {
                q.earlyStatus = BrassEquivStatus::Unsupported;
                q.earlyDiag = "TypedArray parameter in Brass MIR must be i64/tagged";
                return q;
            }
            ilArgNodes.push_back(q.ctx.make_const(0, 64));
            mirParamVars[pIdx] = boxedTaParams[taSlot];
            continue;
        }
        BVNodeId v32 = q.ctx.make_var("arg_" + std::to_string(i), 32, false);
        q.raw32Vars.push_back(v32);
        BVNodeId s64 = q.ctx.make_sext(v32, 32);
        BVNodeId f64 = q.ctx.make_unary(BVOp::SiToFp, s64, 64);
        ilArgNodes.push_back(f64);

        if (pt == brass::Type::i32()) {
            mirParamVars[pIdx] = v32;
        } else if (pt == brass::Type::f64() || pt == brass::Type::i64() || pt.is_tagged()) {
            mirParamVars[pIdx] = f64;
        } else {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "Unsupported source parameter type in Brass MIR lowering TV";
            return q;
        }
    }
    q.domainGuard = buildDomainGuard(q.ctx, q.raw32Vars, opts.domainMin, opts.domainMax);

    // 1) Symbolically execute Bronze IL in IEEE-754 float mode (exact JS Number semantics).
    CertifiedTaState ilTa;
    q.taBoundsViol = q.ctx.make_const(0, 1);
    q.taValRangeViol = q.ctx.make_const(0, 1);
    q.taBufDiff = q.ctx.make_const(0, 1);
    std::string reason;
    if (hasTa) {
        if (!runTypedArrayIlSymbolic(q.ctx, ilMod, ilFn, ilArgNodes, initTa, opts,
                                     q.ilRet, q.ilKind, q.ilThrew, q.ilExceed, ilTa, reason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "Bronze IL TypedArray symbolic execution unsupported: " + reason;
            return q;
        }
        q.taBoundsViol = ilTa.oob;
        q.taValRangeViol = ilTa.badVal;
    } else {
        SymbolicHeapTable heapTable(q.ctx);
        heapTable.setFloatMode(true);
        heapTable.setNumericParams(true);
        heapTable.setDomainBounds(opts.domainMin, opts.domainMax);
        if (!runPurePrimitiveIlSymbolic(q.ctx, ilMod, ilFn, ilArgNodes, opts.strictJs32Bitwise,
                                        heapTable, q.ilRet, q.ilKind, q.ilThrew, q.ilExceed, reason)) {
            q.earlyStatus = BrassEquivStatus::Unsupported;
            q.earlyDiag = "Bronze IL symbolic execution unsupported: " + reason;
            return q;
        }
    }

    // 2) Symbolically execute lowered Brass MIR in the EXACT SAME BVContext.
    q.slowPathReached = q.ctx.make_const(0, 1);
    BVNodeId activeCallCond = q.ctx.make_const(1, 1);
    BVNodeId nestedTrap = q.ctx.make_const(0, 1);
    BVNodeId nestedIncomplete = q.ctx.make_const(0, 1);
    BVNodeId nestedMissingRet = q.ctx.make_const(0, 1);
    BVNodeId nestedExtStore = q.ctx.make_const(0, 1);
    bool nestedHitTrunc = false;
    const brass::Module* mirMod = mirFn.parent();
    std::unordered_set<std::string> definedIlFnNames;
    for (const auto& f : ilMod.functions) {
        if (!f.isExternal && !f.isEntryPoint && !f.name.empty()) definedIlFnNames.insert(f.name);
    }
    std::unordered_set<const brass::Function*> activeMirCalls = {&mirFn};
    uint32_t mirCallDepth = 0;
    std::string mirCallErr;

    EquivOptions eopts;
    eopts.max_sat_conflicts = opts.maxSatConflicts;
    eopts.loop_unroll_bound = opts.loopUnrollBound;

    SymExecRegionConfig rcfg;
    rcfg.forbid_solver_rewrites = true;
    rcfg.model_call_with_mem = [&](const brass::Instruction* call, const std::vector<BVNodeId>& callArgs,
                                   BVNodeId& cond, std::vector<brass::verify::SymStore>& callerStores,
                                   BVNodeId& scalar, std::vector<BVNodeId>&) -> bool {
        BVNodeId effCond = q.ctx.make_binary(BVOp::And, activeCallCond, cond, 1);
        const bool isPatchable = (call->opcode() == brass::Opcode::patchable_call);
        const std::string_view sym = call->symbol();
        const bool isAllowedCallee =
            !sym.empty() &&
            (definedIlFnNames.count(std::string(sym)) > 0 ||
             sym.starts_with("__bronze_shared_") ||
             (hasTa && (sym == "__bronze_view_get_stub" || sym == "__bronze_view_set_stub")));
        const brass::Function* calleeMir =
            (!isPatchable && isAllowedCallee && mirMod) ? mirMod->get_function(sym) : nullptr;
        if (!calleeMir || calleeMir->blocks().empty()) {
            // Runtime slow-path helper (e.g. `bronze_add`, `bronze_elem_get`, `bronze_stack_overflow`):
            // tracked in `slowPathReached` and formally proved UNSAT via `il_mir_no_slow_path`!
            q.slowPathReached = q.ctx.make_binary(BVOp::Or, q.slowPathReached, effCond, 1);
            q.slowCallSites.emplace_back(std::string(call->symbol()), effCond);
            uint32_t rw = call->type().is_void() ? 0u : brass::verify::type_bv_width(call->type());
            scalar = rw > 0 ? q.ctx.make_const(0, rw) : UINT32_MAX;
            return true;
        }
        if (mirCallDepth >= 4 || activeMirCalls.count(calleeMir) > 0) {
            mirCallErr = "recursive or too-deep Brass MIR helper call '" + std::string(call->symbol()) + "'";
            return false;
        }
        if (!calleeMir->return_type().is_void() && brass::verify::type_bv_width(calleeMir->return_type()) == 0) {
            mirCallErr = "non-scalar Brass MIR helper return type unsupported for '" + std::string(call->symbol()) + "'";
            return false;
        }
        if (callArgs.size() != calleeMir->param_count() || call->type() != calleeMir->return_type()) {
            mirCallErr = "Brass MIR helper call signature mismatch for '" + std::string(call->symbol()) + "'";
            return false;
        }
        for (size_t p = 0; p < callArgs.size(); ++p) {
            const uint32_t pw = brass::verify::type_bv_width(calleeMir->param_type(p));
            if (pw == 0 || q.ctx.width(callArgs[p]) != pw) {
                mirCallErr = "Brass MIR helper call argument width mismatch";
                return false;
            }
        }
        const BVNodeId savedCond = activeCallCond;
        activeCallCond = effCond;
        activeMirCalls.insert(calleeMir);
        ++mirCallDepth;
        SymExecRegionConfig subCfg = rcfg;
        subCfg.initial_stores = callerStores;
        subCfg.initial_alloca_addr = brass::verify::kSymAllocaRegionBase +
                                     static_cast<uint64_t>(mirCallDepth) * 0x100000ULL;
        const size_t prevStoreCount = callerStores.size();
        SymExecOutput subOut =
            brass::verify::symbolically_execute_mir_region(q.ctx, *calleeMir, callArgs, initMem, eopts, subCfg);
        --mirCallDepth;
        activeMirCalls.erase(calleeMir);
        activeCallCond = savedCond;
        if (!subOut.supported || subOut.has_type_error || !subOut.guard_exits.empty()) {
            mirCallErr = !subOut.guard_exits.empty()
                ? "Brass MIR helper guard exit unsupported in IL==MIR TV"
                : ("Brass MIR helper symbolic execution unsupported: " + subOut.error_msg);
            return false;
        }
        nestedTrap = q.ctx.make_binary(BVOp::Or, nestedTrap, q.ctx.make_binary(BVOp::And, effCond, subOut.trapped, 1), 1);
        nestedIncomplete = q.ctx.make_binary(
            BVOp::Or, nestedIncomplete,
            q.ctx.make_binary(BVOp::And, effCond, q.ctx.make_unary(BVOp::Not, subOut.completed, 1), 1), 1);
        BVNodeId subNoRet = q.ctx.make_binary(
            BVOp::And, q.ctx.make_unary(BVOp::Not, subOut.trapped, 1),
            q.ctx.make_unary(BVOp::Not, subOut.returned, 1), 1);
        nestedMissingRet = q.ctx.make_binary(
            BVOp::Or, nestedMissingRet, q.ctx.make_binary(BVOp::And, effCond, subNoRet, 1), 1);
        if (subOut.hit_truncation) nestedHitTrunc = true;
        // Narrow the caller's live path condition when the callee may trap or
        // hit loop truncation so subsequent caller instructions do not run on
        // aborted paths (avoid wrapping `cond` in tautological diamond `completed`
        // expressions when the callee neither traps nor truncates).
        const auto& ns = q.ctx.nodes();
        const bool subMayTrap = !(ns[subOut.trapped].op == BVOp::Const && ns[subOut.trapped].imm == 0);
        if (subMayTrap) {
            cond = q.ctx.make_binary(BVOp::And, cond, q.ctx.make_unary(BVOp::Not, subOut.trapped, 1), 1);
        }
        if (subOut.hit_truncation) {
            cond = q.ctx.make_binary(BVOp::And, cond, subOut.completed, 1);
        }
        for (size_t si = prevStoreCount; si < subOut.stores.size(); ++si) {
            const auto& s = subOut.stores[si];
            if (s.is_local_alloca || s.is_synthetic_stack_arg) continue;
            if (hasTa) {
                brass::verify::SymStore guarded = s;
                guarded.guard = q.ctx.make_binary(BVOp::And, effCond, s.guard, 1);
                callerStores.push_back(guarded);
            } else {
                nestedExtStore = q.ctx.make_binary(
                    BVOp::Or, nestedExtStore, q.ctx.make_binary(BVOp::And, effCond, s.guard, 1), 1);
            }
        }
        scalar = calleeMir->return_type().is_void() ? UINT32_MAX : subOut.ret_val;
        return true;
    };

    q.mirOut = brass::verify::symbolically_execute_mir_region(q.ctx, mirFn, mirParamVars, initMem, eopts, rcfg);
    if (!mirCallErr.empty() || !q.mirOut.supported || q.mirOut.has_type_error || !q.mirOut.guard_exits.empty()) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = !mirCallErr.empty() ? mirCallErr
            : (!q.mirOut.guard_exits.empty()
                ? "Brass MIR guard exits unsupported in Bronze IL == Brass MIR TV"
                : ("Brass MIR symbolic execution unsupported: " + q.mirOut.error_msg));
        return q;
    }
    q.mirOut.trapped = q.ctx.make_binary(BVOp::Or, q.mirOut.trapped, nestedTrap, 1);
    q.mirOut.completed = q.ctx.make_binary(BVOp::And, q.mirOut.completed, q.ctx.make_unary(BVOp::Not, nestedIncomplete, 1), 1);
    q.mirOut.returned = q.ctx.make_binary(BVOp::And, q.mirOut.returned, q.ctx.make_unary(BVOp::Not, nestedMissingRet, 1), 1);

    // 3) Compare throw/trap behavior & return value under exact Bronze NaN-boxing ABI
    //    and ECMA-262 SameValue (-0.0 != +0.0) semantics.
    q.trapDiff = q.ctx.make_binary(BVOp::Xor, q.ilThrew, q.mirOut.trapped, 1);
    BVNodeId noTrap = q.ctx.make_binary(
        BVOp::And, q.ctx.make_unary(BVOp::Not, q.ilThrew, 1),
        q.ctx.make_unary(BVOp::Not, q.mirOut.trapped, 1), 1);
    BVNodeId mirMissingRet = q.ctx.make_binary(BVOp::And, noTrap, q.ctx.make_unary(BVOp::Not, q.mirOut.returned, 1), 1);

    const brass::Type rty = mirFn.return_type();
    BVNodeId valNe = q.ctx.make_const(0, 1);
    if (rty == brass::Type::i64() || rty.is_tagged()) {
        BVNodeId expectedBits = encodeIlReturnAsBronzeAbi64(q.ctx, q.ilRet, q.ilKind, /*ilFloatMode=*/true);
        BVNodeId isNum = q.ctx.make_binary(BVOp::Eq, q.ilKind, q.ctx.make_const(kKindNumber, kKindWidth), 1);
        // For Numbers: SameValue equality (-0.0 != +0.0, all NaNs equal) AND
        // verify Brass MIR's bits are within the NaN-boxed number range `<= BRONZE_ABI_NUMBER_MAX_BITS`.
        BVNodeId mirIsNumTag = q.ctx.make_binary(
            BVOp::Ule, q.mirOut.ret_val, q.ctx.make_const(BRONZE_ABI_NUMBER_MAX_BITS, 64), 1);
        BVNodeId numDiff = q.ctx.make_binary(
            BVOp::Or, q.ctx.make_unary(BVOp::Not, mirIsNumTag, 1),
            floatValuesDifferSameValue(q.ctx, expectedBits, q.mirOut.ret_val), 1);
        BVNodeId taggedDiff = q.ctx.make_binary(BVOp::Ne, expectedBits, q.mirOut.ret_val, 1);
        valNe = q.ctx.make_ite(isNum, numDiff, taggedDiff);
    } else if (rty == brass::Type::f64()) {
        BVNodeId isNum = q.ctx.make_binary(BVOp::Eq, q.ilKind, q.ctx.make_const(kKindNumber, kKindWidth), 1);
        valNe = q.ctx.make_binary(
            BVOp::Or, q.ctx.make_unary(BVOp::Not, isNum, 1),
            floatValuesDifferSameValue(q.ctx, q.ilRet, q.mirOut.ret_val), 1);
    } else if (rty == brass::Type::i32()) {
        if (ilFn.returnType == il::Type::Bool) {
            BVNodeId isBool = q.ctx.make_binary(BVOp::Eq, q.ilKind, q.ctx.make_const(kKindBool, kKindWidth), 1);
            BVNodeId ilB = jsBoolTruth(q.ctx, q.ilRet, /*floatMode=*/true);
            BVNodeId mirB = q.ctx.make_binary(BVOp::Ne, q.mirOut.ret_val, q.ctx.make_const(0, 32), 1);
            valNe = q.ctx.make_binary(
                BVOp::Or, q.ctx.make_unary(BVOp::Not, isBool, 1),
                q.ctx.make_binary(BVOp::Xor, ilB, mirB, 1), 1);
        } else {
            BVNodeId isNum = q.ctx.make_binary(BVOp::Eq, q.ilKind, q.ctx.make_const(kKindNumber, kKindWidth), 1);
            BVNodeId mirAsF64 = q.ctx.make_unary(BVOp::SiToFp, q.ctx.make_sext(q.mirOut.ret_val, 32), 64);
            valNe = q.ctx.make_binary(
                BVOp::Or, q.ctx.make_unary(BVOp::Not, isNum, 1),
                floatValuesDifferSameValue(q.ctx, q.ilRet, mirAsF64), 1);
        }
    } else if (rty.is_void()) {
        if (ilFn.returnType != il::Type::Void) {
            q.earlyStatus = BrassEquivStatus::Counterexample;
            q.earlyDiag = "Brass MIR returns void while Bronze IL function has non-void return type";
            return q;
        }
        valNe = q.ctx.make_binary(BVOp::Ne, q.ilKind, q.ctx.make_const(kKindNullish, kKindWidth), 1);
    } else {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "Unsupported Brass MIR return type in Bronze IL == Brass MIR TV";
        return q;
    }

    q.retDiff = q.ctx.make_binary(
        BVOp::Or, mirMissingRet,
        q.ctx.make_binary(BVOp::And, q.ctx.make_binary(BVOp::And, noTrap, q.mirOut.returned, 1), valNe, 1), 1);
    q.externalStoreReached = nestedExtStore;
    if (hasTa) {
        checkMirTypedArrayFinalState(q.ctx, ilTa, initMem, q.mirOut.stores, q.externalStoreReached, q.taBufDiff);
    } else {
        for (const auto& s : q.mirOut.stores) {
            if (!s.is_local_alloca && !s.is_synthetic_stack_arg) {
                q.externalStoreReached = q.ctx.make_binary(BVOp::Or, q.externalStoreReached, s.guard, 1);
            }
        }
    }
    BVNodeId anyTrunc = q.ctx.make_binary(BVOp::Or, q.ilExceed, q.ctx.make_unary(BVOp::Not, q.mirOut.completed, 1), 1);
    const bool mirTruncated = q.mirOut.hit_truncation || nestedHitTrunc;
    const bool ilMayExceed = !(q.ctx.nodes()[q.ilExceed].op == BVOp::Const && q.ctx.nodes()[q.ilExceed].imm == 0);
    BVNodeId mismatchTrunc = mirTruncated ? anyTrunc : (ilMayExceed ? q.ilExceed : q.ctx.make_const(0, 1));
    BVNodeId noTrunc = q.ctx.make_unary(BVOp::Not, mismatchTrunc, 1);
    BVNodeId noSlow = q.ctx.make_unary(BVOp::Not, q.slowPathReached, 1);
    BVNodeId noTaViol = q.ctx.make_unary(
        BVOp::Not, q.ctx.make_binary(BVOp::Or, q.taBoundsViol, q.taValRangeViol, 1), 1);
    BVNodeId taDiffNoTrap = q.ctx.make_binary(BVOp::And, noTrap, q.taBufDiff, 1);
    BVNodeId anyMismatch = q.ctx.make_binary(
        BVOp::Or, q.trapDiff, q.ctx.make_binary(BVOp::Or, q.retDiff, taDiffNoTrap, 1), 1);
    BVNodeId activeDom = q.ctx.make_binary(BVOp::And, q.domainGuard, noTrunc, 1);
    q.taBoundsViol = q.ctx.make_binary(BVOp::And, activeDom, q.taBoundsViol, 1);
    q.taValRangeViol = q.ctx.make_binary(BVOp::And, activeDom, q.taValRangeViol, 1);
    q.mismatch = q.ctx.make_binary(
        BVOp::And, q.ctx.make_binary(BVOp::And, q.ctx.make_binary(BVOp::And, activeDom, noSlow, 1), noTaViol, 1),
        anyMismatch, 1);
    q.truncated = q.ctx.make_binary(BVOp::And, q.domainGuard, anyTrunc, 1);
    return q;
}

std::vector<ExpectedVcItem> buildIlMirVcs(BuiltIlMirQuery& q) {
    BVNodeId slowInDom = q.ctx.make_binary(BVOp::And, q.domainGuard, q.slowPathReached, 1);
    BVNodeId extStoreInDom = q.ctx.make_binary(BVOp::And, q.domainGuard, q.externalStoreReached, 1);
    std::vector<ExpectedVcItem> vcs = {{"il_mir_mismatch", q.mismatch, true}};
    const bool noTaViolConst = q.ctx.nodes()[q.taBoundsViol].op == BVOp::Const && q.ctx.nodes()[q.taBoundsViol].imm == 0;
    if (!noTaViolConst) vcs.push_back({"il_mir_ta_bounds", q.taBoundsViol, true});
    const bool noTaValRangeConst =
        q.ctx.nodes()[q.taValRangeViol].op == BVOp::Const && q.ctx.nodes()[q.taValRangeViol].imm == 0;
    if (!noTaValRangeConst) vcs.push_back({"il_mir_ta_value_range", q.taValRangeViol, false});
    const bool noSlowConst = q.ctx.nodes()[slowInDom].op == BVOp::Const && q.ctx.nodes()[slowInDom].imm == 0;
    if (!noSlowConst) vcs.push_back({"il_mir_no_slow_path", slowInDom, false});
    const bool noExtStoreConst = q.ctx.nodes()[extStoreInDom].op == BVOp::Const && q.ctx.nodes()[extStoreInDom].imm == 0;
    if (!noExtStoreConst) vcs.push_back({"il_mir_no_external_store", extStoreInDom, false});
    const bool notTrunc = q.ctx.nodes()[q.truncated].op == BVOp::Const && q.ctx.nodes()[q.truncated].imm == 0;
    if (!notTrunc) vcs.push_back({"il_mir_no_truncation", q.truncated, false});
    return vcs;
}

std::string formatIlMirCex(const il::Function& fn, const BuiltIlMirQuery& q, const std::vector<uint64_t>& model) {
    std::ostringstream d;
    d << "Bronze IL != Brass MIR counterexample in @" << (fn.displayName.empty() ? fn.name : fn.displayName)
      << " (trap_diff=" << q.ctx.eval_concrete(q.trapDiff, model)
      << ", ret_diff=" << q.ctx.eval_concrete(q.retDiff, model)
      << ", ta_bounds=" << q.ctx.eval_concrete(q.taBoundsViol, model)
      << ", ta_buf_diff=" << q.ctx.eval_concrete(q.taBufDiff, model)
      << ", slow_path=" << q.ctx.eval_concrete(q.slowPathReached, model);
    for (const auto& [sym, sc] : q.slowCallSites) {
        if (q.ctx.eval_concrete(sc, model) != 0) {
            d << ", slow_call=@" << sym;
            break;
        }
    }
    d << ", il_ret=0x" << std::hex << q.ctx.eval_concrete(q.ilRet, model)
      << ", mir_ret=0x" << q.ctx.eval_concrete(q.mirOut.ret_val, model) << std::dec << ")";
    return d.str();
}

}  // namespace

CertifiedMirEquivResult proveIlPassEquivCertified(
    const il::Module& beforeMod, const il::Function& beforeFn,
    const il::Module& afterMod, const il::Function& afterFn,
    const CertifiedIlTvOptions& opts) {

    if (usesRichIlMirTv(opts)) {
        return proveRichIlPassEquivCertified(beforeMod, beforeFn, afterMod, afterFn, opts);
    }
    BuiltIlPassQuery q = buildIlPassQuery(beforeMod, beforeFn, afterMod, afterFn, opts);
    const CertifiedMirEquivOptions copts = toBrassCertOpts(opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        CertifiedMirEquivResult out;
        out.constructed_without_rewrites = opts.rawNoRewrite;
        out.equiv = EquivResult{q.earlyStatus, {}, q.earlyDiag};
        return out;
    }
    return solve_vc_list_certified_result(
        q.ctx, buildIlPassVcs(q),
        "Bronze IL pass certified TV for @" + (beforeFn.displayName.empty() ? beforeFn.name : beforeFn.displayName),
        copts, [&](const std::vector<uint64_t>& model) { return formatIlPassCex(beforeFn, q, model); });
}

bool verifyIlPassCertificate(
    const il::Module& beforeMod, const il::Function& beforeFn,
    const il::Module& afterMod, const il::Function& afterFn,
    const CertifiedMirEquivResult& cert, const CertifiedIlTvOptions& opts, std::string* errOut) {

    if (usesRichIlMirTv(opts)) {
        return verifyRichIlPassCertificate(beforeMod, beforeFn, afterMod, afterFn, cert, opts, errOut);
    }
    BuiltIlPassQuery q = buildIlPassQuery(beforeMod, beforeFn, afterMod, afterFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        return fail_cert(errOut, "re-derived Bronze IL pass query failed: " + q.earlyDiag);
    }
    return verify_vc_list_result_zero_sat(
        q.ctx, buildIlPassVcs(q),
        "Bronze IL pass certified TV for @" + (beforeFn.displayName.empty() ? beforeFn.name : beforeFn.displayName),
        cert, toBrassCertOpts(opts), errOut);
}

CertifiedMirEquivResult proveIlToBrassMirEquivCertified(
    const il::Module& ilMod, const il::Function& ilFn,
    const brass::Function& mirFn, const CertifiedIlTvOptions& opts) {

    if (usesRichIlMirTv(opts)) {
        return proveRichIlToBrassMirEquivCertified(ilMod, ilFn, mirFn, opts);
    }
    BuiltIlMirQuery q = buildIlToBrassMirQuery(ilMod, ilFn, mirFn, opts);
    const CertifiedMirEquivOptions copts = toBrassCertOpts(opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        CertifiedMirEquivResult out;
        out.constructed_without_rewrites = opts.rawNoRewrite;
        out.equiv = EquivResult{q.earlyStatus, {}, q.earlyDiag};
        return out;
    }
    return solve_vc_list_certified_result(
        q.ctx, buildIlMirVcs(q),
        "Bronze IL == Brass MIR certified lowering TV for @" + (ilFn.displayName.empty() ? ilFn.name : ilFn.displayName),
        copts, [&](const std::vector<uint64_t>& model) { return formatIlMirCex(ilFn, q, model); });
}

bool verifyIlToBrassMirCertificate(
    const il::Module& ilMod, const il::Function& ilFn,
    const brass::Function& mirFn, const CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts, std::string* errOut) {

    if (usesRichIlMirTv(opts)) {
        return verifyRichIlToBrassMirCertificate(ilMod, ilFn, mirFn, cert, opts, errOut);
    }
    BuiltIlMirQuery q = buildIlToBrassMirQuery(ilMod, ilFn, mirFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        return fail_cert(errOut, "re-derived Bronze IL == Brass MIR query failed: " + q.earlyDiag);
    }
    return verify_vc_list_result_zero_sat(
        q.ctx, buildIlMirVcs(q),
        "Bronze IL == Brass MIR certified lowering TV for @" + (ilFn.displayName.empty() ? ilFn.name : ilFn.displayName),
        cert, toBrassCertOpts(opts), errOut);
}

}  // namespace bronze::check
