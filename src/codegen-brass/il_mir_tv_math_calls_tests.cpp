// M36: End-to-end 3-stage certified translation validation (JS AST == Unopt Bronze IL
// == Opt Bronze IL == Brass MIR) for pinned pure Math.* intrinsics (imul, abs, min, max,
// floor, ceil) and bounded pure top-level helper calls, plus surgical positive/negative
// callee & caller mutation tests and fail-closed soundness checks.

#include <doctest/doctest.h>

#include "check/prove_equiv.h"
#include "check/prove_il_mir_equiv.h"
#include "check/prove_js_il_equiv.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "il/verifier.h"
#include "opt/pipeline/pipeline.h"
#include "support/diagnostics.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>

#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace bronze;

namespace {

const il::Function* findIlFnM36(const il::Module& mod, std::string_view name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) {
            return &f;
        }
    }
    return nullptr;
}

il::Function* findIlFnMutM36(il::Module& mod, std::string_view name) {
    for (auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) {
            return &f;
        }
    }
    return nullptr;
}

bool lowerSourceToIlM36(std::string_view src, il::Module& outMod) {
    std::string err;
    if (!check::lowerSingleSourceForEquiv(src, "il_mir_tv_m36.js", outMod, &err)) {
        INFO("IL lowering failed: " << err);
        return false;
    }
    DiagnosticSink diags;
    return il::verify(outMod, diags);
}

bool optimizeIlModuleM36(il::Module& mod) {
    DiagnosticSink diags;
    opt::OptimizeOptions opts;
    opts.verify = true;
    opts.diags = &diags;
    opts.hoistLoops = true;
    opts.maxRounds = 3;
    return opt::optimizeModule(mod, nullptr, opts).ok;
}

std::unique_ptr<brass::Module> translateIlToBrassMirM36(const il::Module& ilMod, bool enableMirOpts) {
    std::vector<std::string> uniqueNames;
    uniqueNames.reserve(ilMod.functions.size());
    for (size_t i = 0; i < ilMod.functions.size(); ++i) {
        const auto& f = ilMod.functions[i];
        uniqueNames.push_back(f.name.empty() ? ("fn_" + std::to_string(i)) : f.name);
    }
    il2mir::BronzeModuleAST ast = codegen::lowerToBrassAst(ilMod, uniqueNames);
    il2mir::TranslatorOptions topts;
    topts.enable_optimizations = enableMirOpts;
    topts.verify_lowered_module = true;
    topts.pin_tls_register = true;
    topts.per_thread_module_data = false;
    brass::DiagnosticReporter diag;
    il2mir::TranslationResult tr = il2mir::translate_bronze_ast(ast, topts, &diag);
    REQUIRE_MESSAGE(tr.success, tr.error_message.c_str());
    REQUIRE(tr.module != nullptr);
    return std::move(tr.module);
}

const brass::Function* findMirFnM36(const brass::Module& mirMod, const il::Function& ilFn) {
    if (const brass::Function* f = mirMod.get_function(ilFn.name)) return f;
    if (!ilFn.displayName.empty()) {
        if (const brass::Function* f = mirMod.get_function(ilFn.displayName)) return f;
    }
    return nullptr;
}

brass::Function* findMirFnMutM36(brass::Module& mirMod, const il::Function& ilFn) {
    if (brass::Function* f = mirMod.get_function(ilFn.name)) return f;
    if (!ilFn.displayName.empty()) {
        if (brass::Function* f = mirMod.get_function(ilFn.displayName)) return f;
    }
    return nullptr;
}

}  // namespace

TEST_CASE("M36 Formal 3-Stage TV: Pinned Math.* Intrinsics (imul/abs/min/max/floor/ceil) And Pure Helper Calls") {
    constexpr const char* kSrc = R"JS(
function helper_imul(x, y) {
    return Math.imul(x | 0, y | 0);
}

function helper_chain(a, b) {
    return (helper_imul(a, b) + helper_imul(b, a)) | 0;
}

function caller_depth2(a, b) {
    return (helper_chain(a, b) ^ (a | 0)) | 0;
}

function clamp_abs_minmax(a) {
    return Math.min(Math.max(Math.abs(a | 0), 0), 100);
}

function floor_half(a) {
    return Math.floor((a | 0) * 0.5);
}

function ceil_half(b) {
    return Math.ceil((b | 0) * 0.5);
}

function signed_zero_math() {
    const c = Math.ceil(-0.5);
    const mn = Math.min(-0, +0);
    const mx = Math.max(-0, +0);
    return (1 / c === -Infinity ? 1 : 0) +
           (1 / mn === -Infinity ? 2 : 0) +
           (1 / mx === Infinity ? 4 : 0);
}

function combo_helper_and_math(a, b) {
    return helper_imul(a, b) + Math.min(Math.max(Math.abs(a | 0), 0), 100);
}
)JS";

    il::Module preMod;
    REQUIRE(lowerSourceToIlM36(kSrc, preMod));
    REQUIRE(preMod.mathPinned);
    il::Module postMod = preMod;
    REQUIRE(optimizeIlModuleM36(postMod));

    auto mirUnopt = translateIlToBrassMirM36(postMod, false);
    auto mirOpt = translateIlToBrassMirM36(postMod, true);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;

    for (const char* fname : {"helper_imul", "helper_chain", "caller_depth2",
                              "clamp_abs_minmax", "floor_half", "ceil_half",
                              "signed_zero_math", "combo_helper_and_math"}) {
        const il::Function* preFn = findIlFnM36(preMod, fname);
        const il::Function* postFn = findIlFnM36(postMod, fname);
        REQUIRE(preFn != nullptr);
        REQUIRE(postFn != nullptr);

        // Stage 1: JS AST == Unopt Bronze IL
        auto jsCert = check::proveJsSourceToIlEquivCertified(kSrc, preMod, *preFn, opts);
        INFO("Stage 1 fn=" << fname << " diag=" << jsCert.equiv.diagnostic);
        CHECK(jsCert.is_equivalent());
        CHECK(jsCert.independently_verified);
        std::string jerr;
        CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(kSrc, preMod, *preFn, jsCert, opts, &jerr), jerr.c_str());

        // Stage 2: Unopt Bronze IL == Opt Bronze IL (with pinned Math lowering!)
        auto passCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
        INFO("Stage 2 fn=" << fname << " diag=" << passCert.equiv.diagnostic);
        CHECK(passCert.is_equivalent());
        CHECK(passCert.independently_verified);
        std::string perr;
        CHECK_MESSAGE(check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, passCert, opts, &perr), perr.c_str());

        // Stage 3: Opt Bronze IL == Brass MIR (both unopt & mir-opt!)
        for (const brass::Module* mMod : {mirUnopt.get(), mirOpt.get()}) {
            const brass::Function* mirFn = findMirFnM36(*mMod, *postFn);
            REQUIRE(mirFn != nullptr);
            auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
            INFO("Stage 3 fn=" << fname << " mirOpt=" << (mMod == mirOpt.get()) << " diag=" << mirCert.equiv.diagnostic);
            CHECK(mirCert.is_equivalent());
            CHECK(mirCert.independently_verified);
            std::string merr;
            CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(postMod, *postFn, *mirFn, mirCert, opts, &merr), merr.c_str());
        }
    }

    // Negative 1 (Caller MIR mutation): mutating ffloor -> fceil in Brass MIR of floor_half
    // MUST be caught as Counterexample in Stage 3!
    {
        auto badMir = translateIlToBrassMirM36(postMod, false);
        const il::Function* floorFn = findIlFnM36(postMod, "floor_half");
        REQUIRE(floorFn != nullptr);
        brass::Function* mirFloor = findMirFnMutM36(*badMir, *floorFn);
        REQUIRE(mirFloor != nullptr);
        bool mutated = false;
        for (auto& bbp : mirFloor->blocks()) {
            for (brass::Instruction* ins = bbp->head(); ins; ins = ins->next()) {
                if (ins->opcode() == brass::Opcode::floor_f64) {
                    ins->set_opcode(brass::Opcode::ceil_f64);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        auto badCert = check::proveIlToBrassMirEquivCertified(postMod, *floorFn, *mirFloor, opts);
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // Negative 2 (Callee MIR mutation): leave caller `helper_chain` untouched, mutate
    // callee `helper_imul`'s `mul` -> `add` in Brass MIR! Stage 3 on `helper_chain` MUST
    // catch the callee bug as Counterexample (proving real interprocedural MIR sym-exec!).
    {
        auto badMir = translateIlToBrassMirM36(postMod, false);
        const il::Function* calleeIl = findIlFnM36(postMod, "helper_imul");
        const il::Function* callerIl = findIlFnM36(postMod, "helper_chain");
        REQUIRE(calleeIl != nullptr);
        REQUIRE(callerIl != nullptr);
        brass::Function* mirCallee = findMirFnMutM36(*badMir, *calleeIl);
        const brass::Function* mirCaller = findMirFnM36(*badMir, *callerIl);
        REQUIRE(mirCallee != nullptr);
        REQUIRE(mirCaller != nullptr);
        bool mutated = false;
        for (auto& bbp : mirCallee->blocks()) {
            for (brass::Instruction* ins = bbp->head(); ins; ins = ins->next()) {
                if (ins->opcode() == brass::Opcode::mul) {
                    ins->set_opcode(brass::Opcode::add);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        auto badCert = check::proveIlToBrassMirEquivCertified(postMod, *callerIl, *mirCaller, opts);
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // Negative 3 (IL MathMin -> MathMax mutation): MUST be caught as Counterexample in Stage 3!
    {
        il::Module badIl = postMod;
        il::Function* badClamp = findIlFnMutM36(badIl, "clamp_abs_minmax");
        REQUIRE(badClamp != nullptr);
        bool mutated = false;
        for (auto& blk : badClamp->blocks) {
            for (auto& ins : blk.instructions) {
                if (ins.op == il::Op::MathFn &&
                    static_cast<il::Intrinsic>(ins.immI32) == il::Intrinsic::MathMin) {
                    ins.immI32 = static_cast<int32_t>(il::Intrinsic::MathMax);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        const brass::Function* mirClamp = findMirFnM36(*mirUnopt, *badClamp);
        REQUIRE(mirClamp != nullptr);
        auto badCert = check::proveIlToBrassMirEquivCertified(badIl, *badClamp, *mirClamp, opts);
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // Negative 4 (Unpinned Math): when mathPinned=false, pinned Math lowering must NOT fire
    // and Stage 3 must fail closed as Unsupported.
    {
        il::Module unpinned;
        REQUIRE(lowerSourceToIlM36("function f_unpinned(a) { return Math.abs(a | 0); }", unpinned));
        unpinned.mathPinned = false;
        il::Module unpinnedOpt = unpinned;
        REQUIRE(optimizeIlModuleM36(unpinnedOpt));
        const il::Function* fnOpt = findIlFnM36(unpinnedOpt, "f_unpinned");
        REQUIRE(fnOpt != nullptr);
        bool hasMathFn = false;
        for (const auto& blk : fnOpt->blocks) {
            for (const auto& ins : blk.instructions) {
                if (ins.op == il::Op::MathFn) hasMathFn = true;
            }
        }
        CHECK_FALSE(hasMathFn);
        auto unpMir = translateIlToBrassMirM36(unpinnedOpt, false);
        const brass::Function* mirFn = findMirFnM36(*unpMir, *fnOpt);
        REQUIRE(mirFn != nullptr);
        CHECK(check::proveIlToBrassMirEquivCertified(unpinnedOpt, *fnOpt, *mirFn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
    }

    // Negative 5 (Recursive helper & depth > 4 helper chain): MUST fail closed as Unsupported in Stage 3!
    {
        constexpr const char* kBadCalls = R"JS(
function rec_bad(n) {
    const k = n | 0;
    return k <= 0 ? 0 : (rec_bad(k - 1) + 1) | 0;
}
function d5(x) { return (x | 0) + 1; }
function d4(x) { return d5(x) + 1; }
function d3(x) { return d4(x) + 1; }
function d2(x) { return d3(x) + 1; }
function d1(x) { return d2(x) + 1; }
function too_deep(x) { return d1(x) + 1; }
)JS";
        il::Module badMod;
        REQUIRE(lowerSourceToIlM36(kBadCalls, badMod));
        auto badMir = translateIlToBrassMirM36(badMod, false);
        for (const char* name : {"rec_bad", "too_deep"}) {
            const il::Function* fn = findIlFnM36(badMod, name);
            REQUIRE(fn != nullptr);
            const brass::Function* mfn = findMirFnM36(*badMir, *fn);
            REQUIRE(mfn != nullptr);
            CHECK(check::proveIlToBrassMirEquivCertified(badMod, *fn, *mfn, opts).equiv.status ==
                  brass::verify::EquivStatus::Unsupported);
        }
    }

    // Negative 6 (C1 soundness: math.imul on Dynamic/non-I32 operands without ToInt32):
    // Stage 2 MUST fail closed (never falsely certify ProvenEquivalent when il2mir would
    // truncate raw f64 bits instead of running ToInt32).
    {
        il::Module pre;
        REQUIRE(lowerSourceToIlM36("function bad_imul(a, b) { return Math.imul(a, b); }", pre));
        il::Module badPost = pre;
        il::Function* badFn = findIlFnMutM36(badPost, "bad_imul");
        const il::Function* preFn = findIlFnM36(pre, "bad_imul");
        REQUIRE(badFn != nullptr);
        REQUIRE(preFn != nullptr);
        bool rewritten = false;
        for (auto& blk : badFn->blocks) {
            for (auto& ins : blk.instructions) {
                if (ins.op == il::Op::MethodCall && ins.operands.size() == 3) {
                    ins.op = il::Op::MathFn;
                    ins.type = il::Type::I32;
                    ins.immI32 = static_cast<int32_t>(il::Intrinsic::MathImul);
                    ins.operands = {ins.operands[1], ins.operands[2]};
                    rewritten = true;
                    break;
                }
            }
            if (rewritten) break;
        }
        REQUIRE(rewritten);
        auto badCert = check::proveIlPassEquivCertified(pre, *preFn, badPost, *badFn, opts);
        CHECK_FALSE(badCert.is_equivalent());
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    }

    // Negative 7 (C1 soundness: math.abs(null) / math.floor(true) lowered directly to MathFn
    // without Number-typed operands): Stage 2 MUST fail closed (never silently coerce null->0/true->1).
    {
        const struct {
            const char* src;
            const char* name;
            il::Intrinsic intr;
        } cases[] = {
            {"function bad_abs_null() { return Math.abs(null); }", "bad_abs_null", il::Intrinsic::MathAbs},
            {"function bad_floor_bool() { return Math.floor(true); }", "bad_floor_bool", il::Intrinsic::MathFloor},
        };
        for (const auto& tc : cases) {
            il::Module pre;
            REQUIRE(lowerSourceToIlM36(tc.src, pre));
            il::Module badPost = pre;
            il::Function* badFn = findIlFnMutM36(badPost, tc.name);
            const il::Function* preFn = findIlFnM36(pre, tc.name);
            REQUIRE(badFn != nullptr);
            REQUIRE(preFn != nullptr);
            bool rewritten = false;
            for (auto& blk : badFn->blocks) {
                for (auto& ins : blk.instructions) {
                    if (ins.op == il::Op::MethodCall && ins.operands.size() == 2) {
                        ins.op = il::Op::MathFn;
                        ins.type = il::Type::F64;
                        ins.immI32 = static_cast<int32_t>(tc.intr);
                        ins.operands = {ins.operands[1]};
                        rewritten = true;
                        break;
                    }
                }
                if (rewritten) break;
            }
            REQUIRE(rewritten);
            auto badCert = check::proveIlPassEquivCertified(pre, *preFn, badPost, *badFn, opts);
            CHECK_FALSE(badCert.is_equivalent());
            CHECK(badCert.equiv.status == brass::verify::EquivStatus::Unsupported);
        }
    }
}

TEST_CASE("M40 Formal 3-Stage TV: Remaining 5 Pure Math.* Intrinsics (clz32/trunc/round/sign/fround) — All 11/11") {
    constexpr const char* kSrc = R"JS(
function clz32_mix(a) {
    const x = a | 0;
    return (Math.clz32(x) + Math.clz32(x ^ -1)) | 0;
}

function trunc_half(a) {
    return Math.trunc((a | 0) * 0.5);
}

function round_half(a) {
    return Math.round((a | 0) * 0.5);
}

function sign_step(a) {
    return Math.sign((a | 0) * 0.5);
}

function fround_half(a) {
    return Math.fround((a | 0) * 0.5);
}

function round_trunc_sign_edges() {
    const rNegHalf = Math.round(-0.5);
    const rPosAlmostHalf = Math.round(0.49999999999999994);
    const rNeg25 = Math.round(-2.5);
    const rPos25 = Math.round(2.5);
    const tNegHalf = Math.trunc(-0.5);
    const sNegZero = Math.sign(-0);
    const cZero = Math.clz32(0);
    const cNeg1 = Math.clz32(-1);
    const fr = Math.fround(1.5);
    return (1 / rNegHalf === -Infinity ? 1 : 0) +
           (1 / rPosAlmostHalf === Infinity ? 2 : 0) +
           (rNeg25 === -2 ? 4 : 0) +
           (rPos25 === 3 ? 8 : 0) +
           (1 / tNegHalf === -Infinity ? 16 : 0) +
           (1 / sNegZero === -Infinity ? 32 : 0) +
           (cZero === 32 && cNeg1 === 0 ? 64 : 0) +
           (fr === 1.5 ? 128 : 0);
}

function all_eleven_math(a, b, mode) {
    const x = a | 0;
    const y = b | 0;
    const h = x * 0.5;
    const k = mode | 0;
    if (k === 0) return Math.imul(x, y);
    if (k === 1) return Math.clz32(x);
    if (k === 2) return Math.min(Math.max(Math.abs(x), 0), 100);
    if (k === 3) return Math.floor(h);
    if (k === 4) return Math.ceil(h);
    if (k === 5) return Math.trunc(h);
    if (k === 6) return Math.round(h);
    if (k === 7) return Math.sign(h);
    return Math.fround(h);
}
)JS";

    il::Module preMod;
    REQUIRE(lowerSourceToIlM36(kSrc, preMod));
    REQUIRE(preMod.mathPinned);
    il::Module postMod = preMod;
    REQUIRE(optimizeIlModuleM36(postMod));

    auto mirUnopt = translateIlToBrassMirM36(postMod, false);
    auto mirOpt = translateIlToBrassMirM36(postMod, true);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;

    // Verify every single one of the 5 newly lowered intrinsics actually emitted Op::MathFn
    // (non-vacuous: proves pinned_math lowered them to inline Brass MIR, not MethodCall!).
    for (const auto& [fname, wantIntr] : std::vector<std::pair<const char*, il::Intrinsic>>{
             {"clz32_mix", il::Intrinsic::MathClz32},
             {"trunc_half", il::Intrinsic::MathTrunc},
             {"round_half", il::Intrinsic::MathRound},
             {"sign_step", il::Intrinsic::MathSign},
             {"fround_half", il::Intrinsic::MathFround},
         }) {
        const il::Function* postFn = findIlFnM36(postMod, fname);
        REQUIRE(postFn != nullptr);
        bool sawIntr = false;
        for (const auto& blk : postFn->blocks) {
            for (const auto& ins : blk.instructions) {
                if (ins.op == il::Op::MathFn && static_cast<il::Intrinsic>(ins.immI32) == wantIntr) {
                    sawIntr = true;
                }
            }
        }
        INFO("Expected pinned MathFn in " << fname);
        CHECK(sawIntr);
    }

    for (const char* fname : {"clz32_mix", "trunc_half", "round_half", "sign_step",
                              "fround_half", "round_trunc_sign_edges", "all_eleven_math"}) {
        const il::Function* preFn = findIlFnM36(preMod, fname);
        const il::Function* postFn = findIlFnM36(postMod, fname);
        REQUIRE(preFn != nullptr);
        REQUIRE(postFn != nullptr);

        // Stage 1: JS AST == Unopt Bronze IL
        auto jsCert = check::proveJsSourceToIlEquivCertified(kSrc, preMod, *preFn, opts);
        INFO("Stage 1 fn=" << fname << " diag=" << jsCert.equiv.diagnostic);
        CHECK(jsCert.is_equivalent());
        CHECK(jsCert.independently_verified);
        std::string jerr;
        CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(kSrc, preMod, *preFn, jsCert, opts, &jerr), jerr.c_str());

        // Stage 2: Unopt Bronze IL == Opt Bronze IL
        auto passCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
        INFO("Stage 2 fn=" << fname << " diag=" << passCert.equiv.diagnostic);
        CHECK(passCert.is_equivalent());
        CHECK(passCert.independently_verified);
        std::string perr;
        CHECK_MESSAGE(check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, passCert, opts, &perr), perr.c_str());

        // Stage 3: Opt Bronze IL == Brass MIR (both unopt & mir-opt!)
        for (const brass::Module* mMod : {mirUnopt.get(), mirOpt.get()}) {
            const brass::Function* mirFn = findMirFnM36(*mMod, *postFn);
            REQUIRE(mirFn != nullptr);
            auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
            INFO("Stage 3 fn=" << fname << " mirOpt=" << (mMod == mirOpt.get()) << " diag=" << mirCert.equiv.diagnostic);
            CHECK(mirCert.is_equivalent());
            CHECK(mirCert.independently_verified);
            std::string merr;
            CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(postMod, *postFn, *mirFn, mirCert, opts, &merr), merr.c_str());
        }
    }

    // Negative 1 (IL mutations on trunc/round/sign/fround): MUST be caught as Counterexample in Stage 3!
    const struct {
        const char* fn;
        il::Intrinsic from;
        il::Intrinsic to;
    } ilMuts[] = {
        {"trunc_half", il::Intrinsic::MathTrunc, il::Intrinsic::MathFloor},
        {"round_half", il::Intrinsic::MathRound, il::Intrinsic::MathFloor},
        {"sign_step", il::Intrinsic::MathSign, il::Intrinsic::MathAbs},
        {"fround_half", il::Intrinsic::MathFround, il::Intrinsic::MathFloor},
    };
    for (const auto& m : ilMuts) {
        il::Module badIl = postMod;
        il::Function* badFn = findIlFnMutM36(badIl, m.fn);
        REQUIRE(badFn != nullptr);
        bool mutated = false;
        for (auto& blk : badFn->blocks) {
            for (auto& ins : blk.instructions) {
                if (ins.op == il::Op::MathFn && static_cast<il::Intrinsic>(ins.immI32) == m.from) {
                    ins.immI32 = static_cast<int32_t>(m.to);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        const brass::Function* mirFn = findMirFnM36(*mirUnopt, *badFn);
        REQUIRE(mirFn != nullptr);
        auto badCert = check::proveIlToBrassMirEquivCertified(badIl, *badFn, *mirFn, opts);
        INFO("Expected Counterexample for IL mutation in " << m.fn);
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // Negative 2 (Brass MIR mutation on clz32_mix): mutating Opcode::clz -> Opcode::not_ MUST fail!
    {
        auto badMir = translateIlToBrassMirM36(postMod, false);
        const il::Function* clzFn = findIlFnM36(postMod, "clz32_mix");
        REQUIRE(clzFn != nullptr);
        brass::Function* mirClz = findMirFnMutM36(*badMir, *clzFn);
        REQUIRE(mirClz != nullptr);
        bool mutated = false;
        for (auto& bbp : mirClz->blocks()) {
            for (brass::Instruction* ins = bbp->head(); ins; ins = ins->next()) {
                if (ins->opcode() == brass::Opcode::clz) {
                    ins->set_opcode(brass::Opcode::not_);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        auto badCert = check::proveIlToBrassMirEquivCertified(postMod, *clzFn, *mirClz, opts);
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // Negative 3 (C1 soundness: MathClz32 on Dynamic/non-I32 & float intrinsics on null/bool):
    // Stage 2 MUST fail closed as Unsupported!
    {
        const struct {
            const char* src;
            const char* name;
            il::Intrinsic intr;
            il::Type resTy;
        } badCases[] = {
            {"function bad_clz_dyn(a) { return Math.clz32(a); }", "bad_clz_dyn", il::Intrinsic::MathClz32, il::Type::I32},
            {"function bad_trunc_bool() { return Math.trunc(true); }", "bad_trunc_bool", il::Intrinsic::MathTrunc, il::Type::F64},
            {"function bad_round_null() { return Math.round(null); }", "bad_round_null", il::Intrinsic::MathRound, il::Type::F64},
            {"function bad_sign_bool() { return Math.sign(true); }", "bad_sign_bool", il::Intrinsic::MathSign, il::Type::F64},
            {"function bad_fround_null() { return Math.fround(null); }", "bad_fround_null", il::Intrinsic::MathFround, il::Type::F64},
        };
        for (const auto& tc : badCases) {
            il::Module pre;
            REQUIRE(lowerSourceToIlM36(tc.src, pre));
            il::Module badPost = pre;
            il::Function* badFn = findIlFnMutM36(badPost, tc.name);
            const il::Function* preFn = findIlFnM36(pre, tc.name);
            REQUIRE(badFn != nullptr);
            REQUIRE(preFn != nullptr);
            bool rewritten = false;
            for (auto& blk : badFn->blocks) {
                for (auto& ins : blk.instructions) {
                    if (ins.op == il::Op::MethodCall && ins.operands.size() == 2) {
                        ins.op = il::Op::MathFn;
                        ins.type = tc.resTy;
                        ins.immI32 = static_cast<int32_t>(tc.intr);
                        ins.operands = {ins.operands[1]};
                        rewritten = true;
                        break;
                    }
                }
                if (rewritten) break;
            }
            REQUIRE(rewritten);
            auto badCert = check::proveIlPassEquivCertified(pre, *preFn, badPost, *badFn, opts);
            CHECK_FALSE(badCert.is_equivalent());
            CHECK(badCert.equiv.status == brass::verify::EquivStatus::Unsupported);
        }
    }
}
