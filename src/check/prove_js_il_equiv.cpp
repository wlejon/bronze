#include "check/prove_js_il_equiv.h"

#include "check/big_stack.h"
#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"
#include "check/prove_js_il_ast_exec.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <verify/certified_vc_internal.hpp>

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
using brass::verify::certified_vc_detail::ExpectedVcItem;
using brass::verify::certified_vc_detail::fail_cert;
using brass::verify::certified_vc_detail::solve_vc_list_certified_result;
using brass::verify::certified_vc_detail::verify_vc_list_result_zero_sat;

CertifiedMirEquivOptions toBrassOpts(const CertifiedIlTvOptions& opts) {
    CertifiedMirEquivOptions c;
    c.raw_no_rewrite = opts.rawNoRewrite;
    c.prefer_lrat_only = opts.preferLratOnly;
    c.retain_sat_proof = opts.retainSatProof;
    c.equiv_opts.max_sat_conflicts = opts.maxSatConflicts;
    c.equiv_opts.loop_unroll_bound = opts.loopUnrollBound;
    return c;
}

bool isPurePrimitiveIlOp(il::Op op) noexcept {
    switch (op) {
        case il::Op::ConstF64:
        case il::Op::ConstI32:
        case il::Op::ConstBool:
        case il::Op::ConstUndefined:
        case il::Op::ConstNull:
        case il::Op::Add:
        case il::Op::Sub:
        case il::Op::Neg:
        case il::Op::Mul:
        case il::Op::Div:
        case il::Op::Mod:
        case il::Op::Pow:
        case il::Op::ToNumeric:
        case il::Op::NumericStep:
        case il::Op::ToInt32:
        case il::Op::BitAnd:
        case il::Op::BitOr:
        case il::Op::BitXor:
        case il::Op::Shl:
        case il::Op::Shr:
        case il::Op::UShr:
        case il::Op::BitNot:
        case il::Op::CmpLt:
        case il::Op::CmpGt:
        case il::Op::CmpLe:
        case il::Op::CmpGe:
        case il::Op::CmpEq:
        case il::Op::CmpNe:
        case il::Op::NumTruthy:
        case il::Op::StrictEq:
        case il::Op::LooseEq:
        case il::Op::RelLt:
        case il::Op::RelGt:
        case il::Op::RelLe:
        case il::Op::RelGe:
        case il::Op::IsNullish:
        case il::Op::IsNumber:
        case il::Op::Box:
        case il::Op::Unbox:
        case il::Op::UnboxF64:
        case il::Op::UnboxI32:
        case il::Op::I32ToF64:
        case il::Op::Ret:
        case il::Op::Throw:
        case il::Op::Jump:
        case il::Op::Branch:
        case il::Op::KeepAlive:
            return true;
        default:
            return false;
    }
}

bool isSupportedPureMathMethod(std::string_view m) noexcept {
    return m == "abs" || m == "min" || m == "max" || m == "imul" ||
           m == "clz32" || m == "sign" || m == "fround" || m == "trunc" ||
           m == "floor" || m == "ceil" || m == "round";
}

bool isSupportedPureMathFn(int32_t imm) noexcept {
    switch (static_cast<il::Intrinsic>(imm)) {
        case il::Intrinsic::MathAbs:
        case il::Intrinsic::MathFloor:
        case il::Intrinsic::MathCeil:
        case il::Intrinsic::MathTrunc:
        case il::Intrinsic::MathRound:
        case il::Intrinsic::MathSign:
        case il::Intrinsic::MathFround:
        case il::Intrinsic::MathMin:
        case il::Intrinsic::MathMax:
        case il::Intrinsic::MathImul:
        case il::Intrinsic::MathClz32:
            return true;
        default:
            return false;
    }
}

bool checkPureIlFunction(const il::Module& ilMod, const il::Function& fn,
                         std::unordered_set<uint32_t>& visiting, uint32_t depth,
                         std::string& reasonOut) {
    if (fn.isExternal || fn.isEntryPoint || fn.blocks.empty()) {
        reasonOut = "IL function is external, entry-point, or empty";
        return false;
    }
    if (fn.hasRestParam || fn.needsArguments) {
        reasonOut = "IL function uses rest/arguments";
        return false;
    }
    if (depth > 0 && (fn.needsEnv || fn.needsThis)) {
        reasonOut = "helper IL function captures env or this";
        return false;
    }
    const size_t firstSrc = fn.firstSourceParam();
    auto usesImplicit = [&](const std::vector<il::ValueId>& ids) {
        for (il::ValueId id : ids) if (id < firstSrc) return true;
        return false;
    };
    std::unordered_set<il::ValueId> mathGlobals;
    std::unordered_map<il::ValueId, uint32_t> funcRefTargets;
    auto checkCallee = [&](uint32_t calleeIdx) -> bool {
        if (depth >= 4) {
            reasonOut = "helper call depth exceeds bound in pure JS->IL TV";
            return false;
        }
        if (calleeIdx >= ilMod.functions.size()) {
            reasonOut = "invalid callee index in pure JS->IL TV";
            return false;
        }
        if (!visiting.insert(calleeIdx).second) {
            reasonOut = "recursive helper call unsupported in pure JS->IL TV";
            return false;
        }
        const bool calleeOk = checkPureIlFunction(
            ilMod, ilMod.functions[calleeIdx], visiting, depth + 1, reasonOut);
        visiting.erase(calleeIdx);
        return calleeOk;
    };
    // Pass 1: validate ops, implicit params, handlers, and collect Math / FunctionRef tokens.
    for (const auto& blk : fn.blocks) {
        if (blk.handler != il::kNoBlock) {
            reasonOut = "exception handler blocks unsupported in JS->IL TV";
            return false;
        }
        for (const auto& inst : blk.instructions) {
            if (usesImplicit(inst.operands) || usesImplicit(inst.target.args) || usesImplicit(inst.elseTarget.args)) {
                reasonOut = "implicit env/this references unsupported in pure JS->IL TV";
                return false;
            }
            if (inst.op == il::Op::GlobalGet) {
                if (ilMod.mathPinned && inst.keyIndex < ilMod.keyConstants.size() &&
                    ilMod.keyConstants[inst.keyIndex] == "Math") {
                    if (inst.result != il::kNoValue) mathGlobals.insert(inst.result);
                    continue;
                }
                reasonOut = "unpinned or non-Math global.get unsupported in pure JS->IL TV";
                return false;
            }
            if (inst.op == il::Op::FunctionRef) {
                if (inst.result == il::kNoValue || inst.calleeIndex >= ilMod.functions.size()) {
                    reasonOut = "invalid func.ref in pure JS->IL TV";
                    return false;
                }
                funcRefTargets[inst.result] = inst.calleeIndex;
                continue;
            }
            if (inst.op == il::Op::MathFn) {
                if (isSupportedPureMathFn(inst.immI32)) continue;
                reasonOut = "unsupported math.* intrinsic in pure JS->IL TV";
                return false;
            }
            if (inst.op == il::Op::MethodCall || inst.op == il::Op::Call || inst.op == il::Op::DynamicCall) {
                continue;
            }
            if (!isPurePrimitiveIlOp(inst.op) || (inst.op == il::Op::Box && inst.operands.empty())) {
                reasonOut = std::string("unsupported IL op in pure JS->IL TV: ") + il::opName(inst.op);
                return false;
            }
        }
    }
    // Pass 2: validate calls and ensure Math / FunctionRef tokens never escape into non-callee operands or phi args.
    auto isSpecialToken = [&](il::ValueId id) {
        return mathGlobals.count(id) > 0 || funcRefTargets.count(id) > 0;
    };
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            for (il::ValueId id : inst.target.args) {
                if (isSpecialToken(id)) {
                    reasonOut = "Math/func.ref token passed across branch edge unsupported in pure JS->IL TV";
                    return false;
                }
            }
            for (il::ValueId id : inst.elseTarget.args) {
                if (isSpecialToken(id)) {
                    reasonOut = "Math/func.ref token passed across branch edge unsupported in pure JS->IL TV";
                    return false;
                }
            }
            size_t allowedSpecialIdx = SIZE_MAX;
            if (inst.op == il::Op::MethodCall) {
                if (inst.operands.empty() || !mathGlobals.count(inst.operands[0]) ||
                    inst.keyIndex >= ilMod.keyConstants.size() ||
                    !isSupportedPureMathMethod(ilMod.keyConstants[inst.keyIndex])) {
                    reasonOut = "unsupported method.call in pure JS->IL TV";
                    return false;
                }
                allowedSpecialIdx = 0;
            } else if (inst.op == il::Op::Call) {
                if (!checkCallee(inst.calleeIndex)) return false;
            } else if (inst.op == il::Op::DynamicCall) {
                if (inst.operands.size() < 2) {
                    reasonOut = "unsupported dynamic call in pure JS->IL TV";
                    return false;
                }
                auto fit = funcRefTargets.find(inst.operands[0]);
                if (fit == funcRefTargets.end() || !checkCallee(fit->second)) {
                    if (reasonOut.empty()) reasonOut = "unsupported dynamic call in pure JS->IL TV";
                    return false;
                }
                allowedSpecialIdx = 0;
            }
            for (size_t oi = 0; oi < inst.operands.size(); ++oi) {
                if (oi == allowedSpecialIdx) continue;
                if (isSpecialToken(inst.operands[oi])) {
                    reasonOut = "Math/func.ref token used as non-callee value unsupported in pure JS->IL TV";
                    return false;
                }
            }
        }
    }
    return true;
}

BVNodeId isF64NaN(BVContext& ctx, BVNodeId f) {
    return ctx.make_unary(BVOp::Not, ctx.make_binary(BVOp::FEq, f, f, 1), 1);
}

BVNodeId floatValuesDifferSameValue(BVContext& ctx, BVNodeId a, BVNodeId b) {
    BVNodeId bothNan = ctx.make_binary(BVOp::And, isF64NaN(ctx, a), isF64NaN(ctx, b), 1);
    BVNodeId ne = ctx.make_binary(BVOp::Ne, a, b, 1);
    return ctx.make_binary(BVOp::And, ne, ctx.make_unary(BVOp::Not, bothNan, 1), 1);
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

struct BuiltJsIlQuery {
    explicit BuiltJsIlQuery(bool rawNoRewrite) : ctx(rawNoRewrite) {}
    BVContext ctx;
    std::vector<BVNodeId> raw32Vars;
    BVNodeId domainGuard = 0;
    BVNodeId astRet = 0, astKind = 0, astExceed = 0;
    BVNodeId ilRet = 0, ilKind = 0, ilThrew = 0, ilExceed = 0;
    BVNodeId kindDiff = 0, valDiff = 0, mismatch = 0, truncated = 0;
    BrassEquivStatus earlyStatus = BrassEquivStatus::ProvenEquivalent;
    std::string earlyDiag;
};

BuiltJsIlQuery buildJsToIlQuery(const ast::Module* astMod,
                                const ast::FunctionDecl& astFn,
                                const il::Module& ilMod,
                                const il::Function& ilFn,
                                const CertifiedIlTvOptions& opts) {
    BuiltJsIlQuery q(opts.rawNoRewrite);
    if (!opts.floatMode) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "JS->IL certified TV requires floatMode=true for exact IEEE-754 semantics";
        return q;
    }
    if (opts.domainMin > opts.domainMax) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "invalid input domain: domainMin > domainMax";
        return q;
    }
    std::string reason;
    std::unordered_set<uint32_t> visiting;
    for (uint32_t fi = 0; fi < ilMod.functions.size(); ++fi) {
        if (&ilMod.functions[fi] == &ilFn) { visiting.insert(fi); break; }
    }
    if (!checkPureIlFunction(ilMod, ilFn, visiting, 0, reason)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = reason;
        return q;
    }
    const size_t nParams = ilFn.callerParamCount();
    if (astFn.params.size() != nParams) {
        q.earlyStatus = BrassEquivStatus::Counterexample;
        q.earlyDiag = "JS AST parameter count differs from Bronze IL callerParamCount (" +
                      std::to_string(astFn.params.size()) + " vs " + std::to_string(nParams) + ")";
        return q;
    }

    std::vector<BVNodeId> argNodes;
    argNodes.reserve(nParams);
    q.raw32Vars.reserve(nParams);
    for (size_t i = 0; i < nParams; ++i) {
        BVNodeId v32 = q.ctx.make_var("arg_" + std::to_string(i), 32, false);
        q.raw32Vars.push_back(v32);
        BVNodeId s64 = q.ctx.make_sext(v32, 32);
        argNodes.push_back(opts.floatMode ? q.ctx.make_unary(BVOp::SiToFp, s64, 64) : s64);
    }
    q.domainGuard = buildDomainGuard(q.ctx, q.raw32Vars, opts.domainMin, opts.domainMax);

    // 1. Run independent direct-AST reference interpreter
    js_il_detail::JsAstSymExec astExec(q.ctx, opts.floatMode, opts.loopUnrollBound);
    astExec.setTopLevelModule(astMod);
    if (!astExec.executeFunction(astFn, argNodes, reason)) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "JS AST symbolic execution unsupported: " + reason;
        return q;
    }
    q.astRet = astExec.returnValue().val;
    q.astKind = astExec.returnValue().kind;
    q.astExceed = astExec.exceededBound();

    // 2. Run Bronze IL symbolic interpreter in the SAME BVContext over the SAME argNodes
    SymbolicHeapTable heapTable(q.ctx);
    heapTable.setFloatMode(opts.floatMode);
    heapTable.setNumericParams(true);
    heapTable.setDomainBounds(opts.domainMin, opts.domainMax);

    SymEvalOutcome ilOut;
    runOnStack(kSymbolicEvalStack, [&] {
        SymbolicIlBuilder ilBuilder(q.ctx, ilMod, opts.strictJs32Bitwise, &heapTable);
        ilOut = ilBuilder.evalFunction(ilFn, argNodes);
        ilBuilder.dropUnchangedModuleFields(ilOut.finalHeap);
    });
    if (!ilOut.supported || !ilOut.hasReturn) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "Bronze IL symbolic execution unsupported: " +
                      (ilOut.unsupportedReason.empty() ? std::string("failed") : ilOut.unsupportedReason);
        return q;
    }
    if (!ilOut.returnObjPath.empty() || ilOut.returnFuncRef != UINT32_MAX ||
        ilOut.returnCtorOf != UINT32_MAX || !ilOut.returnGlobalRef.empty() ||
        !ilOut.returnArray.empty() || ilOut.finalHeap.world != ilOut.finalHeap.startWorld ||
        !heapTable.opaqueCallNames().empty() || !ilOut.finalHeap.writes.empty() ||
        !ilOut.finalHeap.symArrays.empty() || !heapTable.varNodes().empty() ||
        heapTable.usedBoundedArrayLen() || heapTable.usedBoundedStringLen()) {
        q.earlyStatus = BrassEquivStatus::Unsupported;
        q.earlyDiag = "heap/non-primitive/side-effect accesses unsupported in pure JS->IL TV";
        return q;
    }
    q.ilRet = ilOut.returnVal;
    q.ilThrew = (ilOut.threwNode != 0) ? ilOut.threwNode : q.ctx.make_const(0, 1);
    q.ilExceed = (ilOut.exceededBoundNode != 0) ? ilOut.exceededBoundNode : q.ctx.make_const(0, 1);
    q.ilKind = (ilOut.returnKind != kNoKind) ? ilOut.returnKind : q.ctx.make_const(kKindNumber, kKindWidth);

    // 3. Build relational equivalence & completeness VCs
    BVNodeId noThrow = q.ctx.make_unary(BVOp::Not, q.ilThrew, 1);
    q.kindDiff = q.ctx.make_binary(BVOp::And, noThrow, q.ctx.make_binary(BVOp::Ne, q.astKind, q.ilKind, 1), 1);

    BVNodeId sameKind = q.ctx.make_binary(BVOp::Eq, q.astKind, q.ilKind, 1);
    BVNodeId isNum = q.ctx.make_binary(BVOp::Eq, q.astKind, q.ctx.make_const(kKindNumber, kKindWidth), 1);
    BVNodeId isBool = q.ctx.make_binary(BVOp::Eq, q.astKind, q.ctx.make_const(kKindBool, kKindWidth), 1);
    BVNodeId numDiff = opts.floatMode
        ? floatValuesDifferSameValue(q.ctx, q.astRet, q.ilRet)
        : q.ctx.make_binary(BVOp::Ne, q.astRet, q.ilRet, 1);
    BVNodeId astB = q.ctx.make_binary(BVOp::Ne, q.astRet, q.ctx.make_const(0, 64), 1);
    BVNodeId ilB = q.ctx.make_binary(BVOp::Ne, q.ilRet, q.ctx.make_const(0, 64), 1);
    BVNodeId boolDiff = q.ctx.make_binary(BVOp::Xor, astB, ilB, 1);
    BVNodeId payloadDiff = q.ctx.make_ite(isNum, numDiff, q.ctx.make_ite(isBool, boolDiff, q.ctx.make_const(0, 1)));
    q.valDiff = q.ctx.make_binary(BVOp::And, q.ctx.make_binary(BVOp::And, noThrow, sameKind, 1), payloadDiff, 1);

    BVNodeId anyTrunc = q.ctx.make_binary(BVOp::Or, q.astExceed, q.ilExceed, 1);
    BVNodeId noTrunc = q.ctx.make_unary(BVOp::Not, anyTrunc, 1);
    BVNodeId anyDiff = q.ctx.make_binary(BVOp::Or, q.ilThrew, q.ctx.make_binary(BVOp::Or, q.kindDiff, q.valDiff, 1), 1);
    q.mismatch = q.ctx.make_binary(BVOp::And, q.ctx.make_binary(BVOp::And, q.domainGuard, noTrunc, 1), anyDiff, 1);
    q.truncated = q.ctx.make_binary(BVOp::And, q.domainGuard, anyTrunc, 1);
    return q;
}

std::vector<ExpectedVcItem> buildJsIlVcs(BuiltJsIlQuery& q) {
    std::vector<ExpectedVcItem> vcs = {{"js_il_mismatch", q.mismatch}};
    const bool notTrunc = q.ctx.nodes()[q.truncated].op == BVOp::Const && q.ctx.nodes()[q.truncated].imm == 0;
    if (!notTrunc) vcs.push_back({"js_il_no_truncation", q.truncated});
    return vcs;
}

std::string formatJsIlCex(const il::Function& fn, const BuiltJsIlQuery& q, const std::vector<uint64_t>& model) {
    std::ostringstream d;
    d << "JS AST != Bronze IL counterexample in @" << (fn.displayName.empty() ? fn.name : fn.displayName)
      << " (il_threw=" << q.ctx.eval_concrete(q.ilThrew, model)
      << ", kind_diff=" << q.ctx.eval_concrete(q.kindDiff, model)
      << ", val_diff=" << q.ctx.eval_concrete(q.valDiff, model)
      << ", ast_ret=0x" << std::hex << q.ctx.eval_concrete(q.astRet, model)
      << ", il_ret=0x" << q.ctx.eval_concrete(q.ilRet, model) << std::dec << ")";
    return d.str();
}

const ast::FunctionDecl* findAstFnForIl(const ast::Module& astMod,
                                        const il::Function& ilFn,
                                        std::string& errOut) {
    // Require unique exact match on `ilFn.name` so nested functions (which have
    // mangled `ilFn.name` even when `displayName` matches a top-level function)
    // and duplicate top-level declarations never silently mismatch.
    const ast::FunctionDecl* match = nullptr;
    size_t count = 0;
    for (const auto& stmt : astMod.body) {
        if (const auto* fd = dynamic_cast<const ast::FunctionDecl*>(stmt.get())) {
            if (fd->name == ilFn.name) {
                match = fd;
                ++count;
            }
        }
    }
    if (count == 0) {
        errOut = "no top-level JS FunctionDecl matching '" + ilFn.name + "'";
        return nullptr;
    }
    if (count > 1) {
        errOut = "ambiguous duplicate top-level JS FunctionDecl '" + ilFn.name + "'";
        return nullptr;
    }
    return match;
}

}  // namespace

CertifiedMirEquivResult proveJsToIlEquivCertified(
    const ast::FunctionDecl& astFn, const il::Module& ilMod,
    const il::Function& ilFn, const CertifiedIlTvOptions& opts) {
    BuiltJsIlQuery q = buildJsToIlQuery(nullptr, astFn, ilMod, ilFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        CertifiedMirEquivResult res;
        res.equiv = {q.earlyStatus, {}, q.earlyDiag};
        res.constructed_without_rewrites = opts.rawNoRewrite;
        return res;
    }
    return solve_vc_list_certified_result(
        q.ctx, buildJsIlVcs(q), "JS AST == Bronze IL @" + astFn.name, toBrassOpts(opts),
        [&](const std::vector<uint64_t>& model) { return formatJsIlCex(ilFn, q, model); });
}

bool verifyJsToIlCertificate(
    const ast::FunctionDecl& astFn, const il::Module& ilMod,
    const il::Function& ilFn, const CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts, std::string* errOut) {
    BuiltJsIlQuery q = buildJsToIlQuery(nullptr, astFn, ilMod, ilFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        return fail_cert(errOut, "failed to re-derive JS->IL query: " + q.earlyDiag);
    }
    return verify_vc_list_result_zero_sat(
        q.ctx, buildJsIlVcs(q), "JS AST == Bronze IL @" + astFn.name,
        cert, toBrassOpts(opts), errOut);
}

CertifiedMirEquivResult proveJsSourceToIlEquivCertified(
    std::string_view jsSource, const il::Module& ilMod,
    const il::Function& ilFn, const CertifiedIlTvOptions& opts) {
    SourceSet sources;
    const auto& buf = sources.add("<js_il_tv.js>", std::string(jsSource));
    DiagnosticSink diags;
    auto tokens = Lexer(buf, diags).lex();
    if (diags.hasErrors()) {
        CertifiedMirEquivResult res;
        res.equiv = {BrassEquivStatus::Unsupported, {}, "JS lex error: " + diags.render(buf)};
        return res;
    }
    auto astMod = Parser(std::move(tokens), diags).parseModule("<js_il_tv.js>");
    if (diags.hasErrors() || !astMod) {
        CertifiedMirEquivResult res;
        res.equiv = {BrassEquivStatus::Unsupported, {}, "JS parse error: " + diags.render(buf)};
        return res;
    }
    std::string findErr;
    const ast::FunctionDecl* astFn = findAstFnForIl(*astMod, ilFn, findErr);
    if (!astFn) {
        CertifiedMirEquivResult res;
        res.equiv = {BrassEquivStatus::Unsupported, {}, findErr};
        return res;
    }
    BuiltJsIlQuery q = buildJsToIlQuery(astMod.get(), *astFn, ilMod, ilFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        CertifiedMirEquivResult res;
        res.equiv = {q.earlyStatus, {}, q.earlyDiag};
        res.constructed_without_rewrites = opts.rawNoRewrite;
        return res;
    }
    return solve_vc_list_certified_result(
        q.ctx, buildJsIlVcs(q), "JS AST == Bronze IL @" + astFn->name, toBrassOpts(opts),
        [&](const std::vector<uint64_t>& model) { return formatJsIlCex(ilFn, q, model); });
}

bool verifyJsSourceToIlCertificate(
    std::string_view jsSource, const il::Module& ilMod,
    const il::Function& ilFn, const CertifiedMirEquivResult& cert,
    const CertifiedIlTvOptions& opts, std::string* errOut) {
    SourceSet sources;
    const auto& buf = sources.add("<js_il_tv.js>", std::string(jsSource));
    DiagnosticSink diags;
    auto tokens = Lexer(buf, diags).lex();
    if (diags.hasErrors()) return fail_cert(errOut, "JS lex error: " + diags.render(buf));
    auto astMod = Parser(std::move(tokens), diags).parseModule("<js_il_tv.js>");
    if (diags.hasErrors() || !astMod) return fail_cert(errOut, "JS parse error: " + diags.render(buf));
    std::string findErr;
    const ast::FunctionDecl* astFn = findAstFnForIl(*astMod, ilFn, findErr);
    if (!astFn) return fail_cert(errOut, findErr);
    BuiltJsIlQuery q = buildJsToIlQuery(astMod.get(), *astFn, ilMod, ilFn, opts);
    if (q.earlyStatus != BrassEquivStatus::ProvenEquivalent) {
        return fail_cert(errOut, "failed to re-derive JS->IL query: " + q.earlyDiag);
    }
    return verify_vc_list_result_zero_sat(
        q.ctx, buildJsIlVcs(q), "JS AST == Bronze IL @" + astFn->name,
        cert, toBrassOpts(opts), errOut);
}

}  // namespace bronze::check
