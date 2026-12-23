#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
#include "check/doctest_counterexample_lines.h"
#include "check/prove_equiv.h"
#include "check/prove_il_mir_equiv.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "il/verifier.h"
#include "opt/pipeline/pipeline.h"
#include "support/diagnostics.h"

#include <brass/mir/builder.hpp>
#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>
#include <brass/verify/sat_proof.hpp>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace bronze;

namespace {

const il::Function* findIlFn(const il::Module& mod, std::string_view name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) {
            return &f;
        }
    }
    return nullptr;
}

il::Function* findIlFnMut(il::Module& mod, std::string_view name) {
    for (auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) {
            return &f;
        }
    }
    return nullptr;
}

bool lowerSourceToIl(std::string_view src, il::Module& outMod) {
    std::string err;
    if (!check::lowerSingleSourceForEquiv(src, "il_mir_tv.js", outMod, &err)) {
        INFO("IL lowering failed: " << err);
        return false;
    }
    DiagnosticSink diags;
    return il::verify(outMod, diags);
}

bool optimizeIlModule(il::Module& mod) {
    DiagnosticSink diags;
    opt::OptimizeOptions opts;
    opts.verify = true;
    opts.diags = &diags;
    opts.hoistLoops = true;
    opts.maxRounds = 3;
    return opt::optimizeModule(mod, nullptr, opts).ok;
}

std::unique_ptr<brass::Module> translateIlToBrassMir(const il::Module& ilMod, bool enableMirOpts) {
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

const brass::Function* findMirFn(const brass::Module& mod, const il::Function& ilFn) {
    if (const brass::Function* f = mod.get_function(ilFn.name)) return f;
    if (!ilFn.displayName.empty()) {
        if (const brass::Function* f = mod.get_function(ilFn.displayName)) return f;
    }
    return nullptr;
}

brass::Function* findMirFnMut(brass::Module& mod, const il::Function& ilFn) {
    if (brass::Function* f = mod.get_function(ilFn.name)) return f;
    if (!ilFn.displayName.empty()) {
        if (brass::Function* f = mod.get_function(ilFn.displayName)) return f;
    }
    return nullptr;
}

constexpr const char* kIlTvCorpusJs = R"JS(
function bit_mix(a, b) {
    const x = (a | 0);
    const y = (b | 0);
    const s = (x + y) | 0;
    const d = (x - y) | 0;
    return (s ^ d ^ ((x & y) << 1)) | 0;
}

function diamond_cse(a, b) {
    const x = (a | 0);
    const y = (b | 0);
    const t1 = (x + y) | 0;
    const t2 = (x + y) | 0;
    if (x < y) {
        return (t1 + t2) | 0;
    }
    return (t1 - y) | 0;
}

function cmp_bool(a, b) {
    return a < b;
}

function nullish_choice(a) {
    if (a === 0) return null;
    if (a < 0) return undefined;
    return a + 1;
}

function bounded_sum(a) {
    const n = (a & 3);
    let acc = 0;
    for (let i = 0; i < n; i = (i + 1) | 0) {
        acc = (acc + i) | 0;
    }
    return acc;
}
)JS";

}  // namespace

TEST_CASE("Formal Bronze IL Pass TV: certified pre-opt == post-opt with LRAT + zero-SAT recheck + negative mutations") {
    il::Module preMod;
    REQUIRE(lowerSourceToIl(kIlTvCorpusJs, preMod));
    il::Module postMod = preMod;
    REQUIRE(optimizeIlModule(postMod));

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.rawNoRewrite = false;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;

    size_t lratCount = 0;
    for (const char* fname : {"bit_mix", "diamond_cse", "cmp_bool", "nullish_choice", "bounded_sum"}) {
        const il::Function* preFn = findIlFn(preMod, fname);
        const il::Function* postFn = findIlFn(postMod, fname);
        REQUIRE(preFn != nullptr);
        REQUIRE(postFn != nullptr);

        auto cert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
        if (!cert.is_equivalent()) {
            std::cerr << "IL pass TV failed on " << fname << ": " << cert.equiv.diagnostic << "\n";
        }
        CHECK(cert.is_equivalent());
        CHECK(cert.independently_verified);
        CHECK((cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof ||
               cert.cert_kind == brass::verify::ProofCertificateKind::ConstantFalse));
        if (cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof && cert.proof_steps_checked > 0) {
            ++lratCount;
        }

        std::string err;
        CHECK_MESSAGE(check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, cert, opts, &err),
                      err.c_str());
    }
    CHECK(lratCount > 0);

    // Negative mutation 1: corrupt `BitXor` -> `BitOr` in post-opt `bit_mix` -> Counterexample + forged cert rejected!
    {
        il::Module badMod = postMod;
        const il::Function* preFn = findIlFn(preMod, "bit_mix");
        il::Function* badFn = findIlFnMut(badMod, "bit_mix");
        REQUIRE(preFn != nullptr);
        REQUIRE(badFn != nullptr);
        auto goodCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *findIlFn(postMod, "bit_mix"), opts);
        REQUIRE(goodCert.is_equivalent());

        bool mutated = false;
        for (auto& blk : badFn->blocks) {
            for (auto& ins : blk.instructions) {
                if (ins.op == il::Op::BitXor) {
                    ins.op = il::Op::BitOr;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        CHECK(check::proveIlPassEquivCertified(preMod, *preFn, badMod, *badFn, opts).equiv.is_counterexample());

        std::string err;
        CHECK_FALSE(check::verifyIlPassCertificate(preMod, *preFn, badMod, *badFn, goodCert, opts, &err));
        CHECK_FALSE(err.empty());
    }

    // Negative mutation 2: corrupt `ConstNull` -> `ConstUndefined` in `nullish_choice` -> kind mismatch Counterexample!
    {
        il::Module badMod = postMod;
        const il::Function* preFn = findIlFn(preMod, "nullish_choice");
        il::Function* badFn = findIlFnMut(badMod, "nullish_choice");
        REQUIRE(preFn != nullptr);
        REQUIRE(badFn != nullptr);
        bool mutated = false;
        for (auto& blk : badFn->blocks) {
            for (auto& ins : blk.instructions) {
                if (ins.op == il::Op::ConstNull) {
                    ins.op = il::Op::ConstUndefined;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        CHECK(check::proveIlPassEquivCertified(preMod, *preFn, badMod, *badFn, opts).equiv.is_counterexample());
    }
}

TEST_CASE("Formal Bronze IL == Brass MIR Lowering TV: certified il2mir with LRAT + zero-SAT recheck + mutations") {
    il::Module ilMod;
    REQUIRE(lowerSourceToIl(kIlTvCorpusJs, ilMod));
    REQUIRE(optimizeIlModule(ilMod));

    // Verify BOTH unoptimized `il2mir` output AND full Brass MIR-optimized output!
    size_t lratCount = 0;
    for (bool enableMirOpts : {false, true}) {
        auto mirMod = translateIlToBrassMir(ilMod, enableMirOpts);

        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.rawNoRewrite = false;
        opts.preferLratOnly = true;
        opts.retainSatProof = true;

        for (const char* fname : {"bit_mix", "diamond_cse", "cmp_bool", "nullish_choice", "bounded_sum"}) {
            const il::Function* ilFn = findIlFn(ilMod, fname);
            REQUIRE(ilFn != nullptr);
            const brass::Function* mirFn = findMirFn(*mirMod, *ilFn);
            REQUIRE(mirFn != nullptr);

            auto cert = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, opts);
            if (!cert.is_equivalent()) {
                std::cerr << "IL==MIR TV failed on " << fname << " (mirOpts=" << enableMirOpts
                          << "): " << cert.equiv.diagnostic << "\n";
            }
            CHECK(cert.is_equivalent());
            CHECK(cert.independently_verified);
            CHECK((cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof ||
                   cert.cert_kind == brass::verify::ProofCertificateKind::ConstantFalse));
            if (cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof && cert.proof_steps_checked > 0) {
                ++lratCount;
            }

            std::string err;
            CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(ilMod, *ilFn, *mirFn, cert, opts, &err),
                          err.c_str());
        }
    }
    CHECK(lratCount > 0);

    // Negative mutation 1: mutate the 32-bit `xor` (`s ^ d`) -> `or` in lowered Brass MIR for `bit_mix`
    // -> MUST report Counterexample AND reject the previously verified certificate!
    {
        auto mirMod = translateIlToBrassMir(ilMod, false);
        const il::Function* ilFn = findIlFn(ilMod, "bit_mix");
        brass::Function* mirFn = findMirFnMut(*mirMod, *ilFn);
        REQUIRE(ilFn != nullptr);
        REQUIRE(mirFn != nullptr);

        check::CertifiedIlTvOptions opts;
        auto goodCert = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, opts);
        REQUIRE(goodCert.is_equivalent());

        bool mutated = false;
        for (const auto& bbp : mirFn->blocks()) {
            for (brass::Instruction* inst = bbp->head(); inst; inst = inst->next()) {
                if (inst->opcode() == brass::Opcode::xor_ && inst->type() == brass::Type::i32()) {
                    inst->set_opcode(brass::Opcode::or_);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        CHECK(check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, opts).equiv.is_counterexample());

        std::string err;
        CHECK_FALSE(check::verifyIlToBrassMirCertificate(ilMod, *ilFn, *mirFn, goodCert, opts, &err));
        CHECK_FALSE(err.empty());
    }

    // Negative mutation 2: corrupt NaN-boxed boolean constant (`BRONZE_ABI_FALSE_BITS` -> `BRONZE_ABI_TRUE_BITS`)
    // or comparison (`lt` -> `gt`) in `cmp_bool` -> Counterexample!
    {
        auto mirMod = translateIlToBrassMir(ilMod, false);
        const il::Function* ilFn = findIlFn(ilMod, "cmp_bool");
        brass::Function* mirFn = findMirFnMut(*mirMod, *ilFn);
        REQUIRE(ilFn != nullptr);
        REQUIRE(mirFn != nullptr);

        bool mutated = false;
        for (const auto& bbp : mirFn->blocks()) {
            for (brass::Instruction* inst = bbp->head(); inst; inst = inst->next()) {
                if (inst->opcode() == brass::Opcode::iconst_i64 &&
                    static_cast<uint64_t>(inst->imm_i64()) == BRONZE_ABI_FALSE_BITS) {
                    inst->set_imm_i64(static_cast<int64_t>(BRONZE_ABI_TRUE_BITS));
                    mutated = true;
                    break;
                }
                if (inst->opcode() == brass::Opcode::slt) {
                    inst->set_opcode(brass::Opcode::sgt);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        check::CertifiedIlTvOptions opts;
        CHECK(check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, opts).equiv.is_counterexample());
    }

    // Negative mutation 3: corrupt tag-check constant `kBronzeNumberMaxBits` (0xFFF8FFFFFFFFFFFFULL) -> `0`
    // so numeric inputs fall into the unmodeled runtime slow path (`il_mir_no_slow_path` MUST reject it!).
    {
        auto mirMod = translateIlToBrassMir(ilMod, false);
        const il::Function* ilFn = findIlFn(ilMod, "cmp_bool");
        brass::Function* mirFn = findMirFnMut(*mirMod, *ilFn);
        REQUIRE(ilFn != nullptr);
        REQUIRE(mirFn != nullptr);

        bool mutated = false;
        for (const auto& bbp : mirFn->blocks()) {
            for (brass::Instruction* inst = bbp->head(); inst; inst = inst->next()) {
                if (inst->opcode() == brass::Opcode::iconst_i64 &&
                    (static_cast<uint64_t>(inst->imm_i64()) == 0xFFF8FFFFFFFFFFFFULL ||
                     static_cast<uint64_t>(inst->imm_i64()) == 0xFFF8000000000000ULL)) {
                    inst->set_imm_i64(0);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        check::CertifiedIlTvOptions opts;
        auto res = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, opts);
        CHECK_FALSE(res.is_equivalent());
        CHECK(res.equiv.status == brass::verify::EquivStatus::Unknown);
        CHECK(res.equiv.diagnostic.find("il_mir_no_slow_path") != std::string::npos);
    }

    // Negative test 4: inverted domain (`domainMin > domainMax`) and `floatMode = false` must be rejected.
    {
        auto mirMod = translateIlToBrassMir(ilMod, false);
        const il::Function* ilFn = findIlFn(ilMod, "cmp_bool");
        const brass::Function* mirFn = findMirFn(*mirMod, *ilFn);
        REQUIRE(ilFn != nullptr);
        REQUIRE(mirFn != nullptr);
        check::CertifiedIlTvOptions badOpts;
        badOpts.domainMin = 10;
        badOpts.domainMax = -10;
        CHECK_FALSE(check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, badOpts).is_equivalent());
        CHECK_FALSE(check::proveIlPassEquivCertified(ilMod, *ilFn, ilMod, *ilFn, badOpts).is_equivalent());

        check::CertifiedIlTvOptions intOpts;
        intOpts.floatMode = false;
        auto noFloatRes = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, intOpts);
        CHECK(noFloatRes.equiv.status == brass::verify::EquivStatus::Unsupported);
    }

    // Negative test 5: void-returning MIR function MUST NOT vacuously prove equivalent to value-returning IL!
    {
        const il::Function* ilFn = findIlFn(ilMod, "cmp_bool");
        REQUIRE(ilFn != nullptr);
        brass::Module voidMod("void_mismatch");
        std::vector<brass::Type> pts(ilFn->params.size(), brass::Type::i64());
        brass::Function* voidFn = voidMod.create_function("cmp_bool", brass::Type::void_type(), pts);
        brass::Builder b(*voidFn);
        brass::BasicBlock* bb0 = b.append_block("entry");
        for (brass::Type pt : pts) b.add_block_param(bb0, pt);
        b.position_at_end(bb0);
        b.build_ret_void();

        check::CertifiedIlTvOptions opts;
        auto res = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *voidFn, opts);
        CHECK(res.equiv.is_counterexample());
    }

    // Negative test 6: SameValue distinguishes `-0.0` from `+0.0` (must report Counterexample, never ProvenEquivalent!).
    {
        il::Module negZeroMod, posZeroMod;
        REQUIRE(lowerSourceToIl("function z(a) { return -a; }", negZeroMod));
        REQUIRE(lowerSourceToIl("function z(a) { return 0 - a; }", posZeroMod));
        const il::Function* fNeg = findIlFn(negZeroMod, "z");
        const il::Function* fPos = findIlFn(posZeroMod, "z");
        REQUIRE(fNeg != nullptr);
        REQUIRE(fPos != nullptr);
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        auto res = check::proveIlPassEquivCertified(negZeroMod, *fNeg, posZeroMod, *fPos, opts);
        CHECK(res.equiv.is_counterexample());
    }

    // Negative test 7: Non-primitive string literals (box.str) & implicit `this` uses are rejected as Unsupported.
    {
        il::Module strMod;
        REQUIRE(lowerSourceToIl(
            "function s() { return 'long_string_literal_12345'; }\n"
            "function scmp() { return 'long_string_literal_12345' === 'long_string_literal_12345'; }\n"
            "function useThis() { return this === 0; }\n", strMod));
        const il::Function* fStr = findIlFn(strMod, "s");
        const il::Function* fScmp = findIlFn(strMod, "scmp");
        const il::Function* fThis = findIlFn(strMod, "useThis");
        REQUIRE(fStr != nullptr);
        REQUIRE(fScmp != nullptr);
        REQUIRE(fThis != nullptr);
        CHECK(check::proveIlPassEquivCertified(strMod, *fStr, strMod, *fStr).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
        CHECK(check::proveIlPassEquivCertified(strMod, *fScmp, strMod, *fScmp).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
        CHECK(check::proveIlPassEquivCertified(strMod, *fThis, strMod, *fThis).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
    }

    // Positive raw_no_rewrite = true check: verify pure-LRAT zero-rewrite certificate on `cmp_bool`!
    {
        auto mirMod = translateIlToBrassMir(ilMod, false);
        const il::Function* ilFn = findIlFn(ilMod, "cmp_bool");
        const brass::Function* mirFn = findMirFn(*mirMod, *ilFn);
        REQUIRE(ilFn != nullptr);
        REQUIRE(mirFn != nullptr);
        check::CertifiedIlTvOptions rawOpts;
        rawOpts.rawNoRewrite = true;
        rawOpts.preferLratOnly = true;
        rawOpts.retainSatProof = true;
        auto cert = check::proveIlToBrassMirEquivCertified(ilMod, *ilFn, *mirFn, rawOpts);
        CHECK(cert.is_equivalent());
        CHECK(cert.constructed_without_rewrites);
        CHECK(cert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof);
        std::string err;
        CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(ilMod, *ilFn, *mirFn, cert, rawOpts, &err), err.c_str());
    }
}

TEST_CASE("Formal Bronze IL == Brass MIR Expanded Corpus: CFG diamonds, switch, short-circuit, bitwise shifts, Math.imul/clz32") {
    constexpr const char* kExpandedJs = R"JS(
function ternary_clamp(a, b) {
    const x = a | 0;
    const y = b | 0;
    return x < y ? x : y;
}

function logic_chain(a, b) {
    const x = a | 0;
    const y = b | 0;
    return (x > 0 && y > 0) ? ((x + y) | 0) : (x || y);
}

function nullish_coalesce(a, b) {
    const t = (a === 0) ? null : ((a < 0) ? undefined : a);
    return t ?? (b | 0);
}

function bool_ops(a, b) {
    return !(a < b) && (a !== b);
}

function multi_branch(a, b) {
    const x = a | 0;
    const y = b | 0;
    if (x < -10) return (x ^ y) | 0;
    else if (x < 0) return (x & y) | 0;
    else if (x < 10) return (x | y) | 0;
    else return (x - y) | 0;
}

function switch_dispatch(a, b) {
    const x = b | 0;
    switch (a & 3) {
        case 0: return (x + 1) | 0;
        case 1: return (x - 1) | 0;
        case 2: return (~x) | 0;
        default: return (x ^ 0x55) | 0;
    }
}

function shifts_const_and_not(a, b) {
    const x = a | 0;
    const y = b | 0;
    return (((x << 3) ^ (y >> 2) ^ (x >>> 1) ^ (~y)) | 0);
}

function var_shift_left(a, b) {
    const x = a | 0;
    const s = b & 7;
    return (x << s) | 0;
}

function var_shift_arith_right(a, b) {
    const x = a | 0;
    const s = b & 7;
    return (x >> s) | 0;
}

function ushr_positive(a, b) {
    return (a >>> (b & 31));
}

function abs_sign_branch(a, b) {
    const x = a | 0;
    const y = b | 0;
    const mag = x < 0 ? ((-x) | 0) : x;
    return (mag ^ (y >>> 1)) | 0;
}

function strict_loose_eq(a, b) {
    return (a === b) === (a == b);
}

function nested_diamond_loop(a, b) {
    const n = a & 3;
    const y = b | 0;
    let acc = 0;
    for (let i = 0; i < n; i = (i + 1) | 0) {
        if ((i & 1) === 0) acc = (acc + y) | 0;
        else acc = (acc ^ i) | 0;
    }
    return acc;
}
)JS";

    il::Module preMod;
    REQUIRE(lowerSourceToIl(kExpandedJs, preMod));
    il::Module postMod = preMod;
    REQUIRE(optimizeIlModule(postMod));
    auto mirModUnopt = translateIlToBrassMir(postMod, false);
    auto mirModOpt = translateIlToBrassMir(postMod, true);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.rawNoRewrite = false;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;

    const char* fns[] = {
        "ternary_clamp", "logic_chain", "nullish_coalesce", "bool_ops",
        "multi_branch", "switch_dispatch", "shifts_const_and_not",
        "var_shift_left", "var_shift_arith_right", "ushr_positive",
        "abs_sign_branch", "strict_loose_eq", "nested_diamond_loop"
    };
    for (const char* fname : fns) {
        const il::Function* preFn = findIlFn(preMod, fname);
        const il::Function* postFn = findIlFn(postMod, fname);
        REQUIRE(preFn != nullptr);
        REQUIRE(postFn != nullptr);

        auto passCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
        if (!passCert.is_equivalent()) {
            std::cerr << "[expanded IL pass] " << fname << " -> " << passCert.equiv.diagnostic << "\n";
        }
        CHECK(passCert.is_equivalent());
        std::string perr;
        CHECK_MESSAGE(check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, passCert, opts, &perr),
                      perr.c_str());

        for (const brass::Module* mirMod : {mirModUnopt.get(), mirModOpt.get()}) {
            const brass::Function* mirFn = findMirFn(*mirMod, *postFn);
            REQUIRE(mirFn != nullptr);
            auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
            if (!mirCert.is_equivalent()) {
                std::cerr << "[expanded IL==MIR] " << fname << " (mirOpt=" << (mirMod == mirModOpt.get())
                          << ") status=" << static_cast<int>(mirCert.equiv.status)
                          << " -> " << mirCert.equiv.diagnostic << "\n";
            }
            CHECK(mirCert.is_equivalent());
            std::string merr;
            CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(postMod, *postFn, *mirFn, mirCert, opts, &merr),
                          merr.c_str());
        }
    }

    // M36: Pinned `Math.imul` now certifies end-to-end across BOTH Stage 2 (IL pass TV)
    // and Stage 3 (Bronze IL == Brass MIR), while unmodeled transcendentals (`Math.sin`)
    // remain fail-closed Unsupported in Stage 3 and non-Math globals (`globalThis.foo`)
    // remain fail-closed Unsupported in Stage 2.
    {
        il::Module mMod;
        REQUIRE(lowerSourceToIl("function g(a, b) { return Math.imul(a | 0, b | 0); }", mMod));
        il::Module mModOpt = mMod;
        REQUIRE(optimizeIlModule(mModOpt));
        const il::Function* gPre = findIlFn(mMod, "g");
        const il::Function* gPost = findIlFn(mModOpt, "g");
        REQUIRE(gPre != nullptr);
        REQUIRE(gPost != nullptr);
        auto mathPassCert = check::proveIlPassEquivCertified(mMod, *gPre, mModOpt, *gPost, opts);
        CHECK(mathPassCert.is_equivalent());
        std::string mperr;
        CHECK_MESSAGE(check::verifyIlPassCertificate(mMod, *gPre, mModOpt, *gPost, mathPassCert, opts, &mperr),
                      mperr.c_str());

        auto mMir = translateIlToBrassMir(mModOpt, false);
        const brass::Function* gMir = findMirFn(*mMir, *gPost);
        REQUIRE(gMir != nullptr);
        auto mathMirCert = check::proveIlToBrassMirEquivCertified(mModOpt, *gPost, *gMir, opts);
        CHECK(mathMirCert.is_equivalent());
        std::string mmerr;
        CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(mModOpt, *gPost, *gMir, mathMirCert, opts, &mmerr),
                      mmerr.c_str());

        il::Module sinMod;
        REQUIRE(lowerSourceToIl("function g_sin(a) { return Math.sin(a | 0); }", sinMod));
        il::Module sinModOpt = sinMod;
        REQUIRE(optimizeIlModule(sinModOpt));
        const il::Function* sinPost = findIlFn(sinModOpt, "g_sin");
        REQUIRE(sinPost != nullptr);
        auto sinMir = translateIlToBrassMir(sinModOpt, false);
        const brass::Function* sinMirFn = findMirFn(*sinMir, *sinPost);
        REQUIRE(sinMirFn != nullptr);
        CHECK(check::proveIlToBrassMirEquivCertified(sinModOpt, *sinPost, *sinMirFn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);

        il::Module gMod;
        REQUIRE(lowerSourceToIl("function g_nonmath(a) { return globalThis.foo + a; }", gMod));
        const il::Function* gnmFn = findIlFn(gMod, "g_nonmath");
        REQUIRE(gnmFn != nullptr);
        CHECK(check::proveIlPassEquivCertified(gMod, *gnmFn, gMod, *gnmFn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
    }
}

TEST_CASE("Formal Bronze IL == Brass MIR Numeric Multiplication: Bounded-Int FMul, Special Scales, And -0.0 Soundness") {
    constexpr const char* kMulJs = R"JS(
function mul_const_i32(a) {
    return (a * 3) | 0;
}

function mul_const_exact(a) {
    return a * 1000;
}

function mul_masked_u16(a, b) {
    const x = a & 0xFFFF;
    const y = b & 0xFFFF;
    return x * y;
}

function mul_signed_24(a, b) {
    const x = (a << 8) >> 8;
    const y = (b << 8) >> 8;
    return x * y;
}

function mul_add_chain(a, b, c) {
    const x = a & 0xFF;
    const y = b & 0xFF;
    return ((x * y) + (c | 0)) | 0;
}

function mul_scale_neg2_half(a) {
    return (a * -2) * -0.5;
}
)JS";

    il::Module preMod;
    REQUIRE(lowerSourceToIl(kMulJs, preMod));
    il::Module postMod = preMod;
    REQUIRE(optimizeIlModule(postMod));
    auto mirModUnopt = translateIlToBrassMir(postMod, false);
    auto mirModOpt = translateIlToBrassMir(postMod, true);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.rawNoRewrite = false;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;

    const char* fns[] = {
        "mul_const_i32", "mul_const_exact", "mul_masked_u16",
        "mul_signed_24", "mul_add_chain", "mul_scale_neg2_half"
    };
    size_t lratCount = 0;
    for (const char* fname : fns) {
        const il::Function* preFn = findIlFn(preMod, fname);
        const il::Function* postFn = findIlFn(postMod, fname);
        REQUIRE(preFn != nullptr);
        REQUIRE(postFn != nullptr);

        auto passCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
        if (!passCert.is_equivalent()) {
            std::cerr << "[mul IL pass] " << fname << " -> " << passCert.equiv.diagnostic << "\n";
        }
        CHECK(passCert.is_equivalent());
        CHECK(passCert.independently_verified);
        std::string perr;
        CHECK_MESSAGE(check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, passCert, opts, &perr),
                      perr.c_str());

        for (const brass::Module* mirMod : {mirModUnopt.get(), mirModOpt.get()}) {
            const brass::Function* mirFn = findMirFn(*mirMod, *postFn);
            REQUIRE(mirFn != nullptr);
            auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
            if (!mirCert.is_equivalent()) {
                std::cerr << "[mul IL==MIR] " << fname << " (mirOpt=" << (mirMod == mirModOpt.get())
                          << ") status=" << static_cast<int>(mirCert.equiv.status)
                          << " -> " << mirCert.equiv.diagnostic << "\n";
            }
            CHECK(mirCert.is_equivalent());
            CHECK(mirCert.independently_verified);
            if (mirCert.cert_kind == brass::verify::ProofCertificateKind::LratSatProof &&
                mirCert.proof_steps_checked > 0) {
                ++lratCount;
            }
            std::string merr;
            CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(postMod, *postFn, *mirFn, mirCert, opts, &merr),
                          merr.c_str());
        }
    }
    CHECK(lratCount > 0);

    // Negative mutation 1: mutate `fmul`/`mul` -> `fadd`/`add` in lowered Brass MIR for `mul_masked_u16`
    // -> MUST report Counterexample and reject the previously verified certificate!
    {
        auto mirMod = translateIlToBrassMir(postMod, false);
        const il::Function* ilFn = findIlFn(postMod, "mul_masked_u16");
        brass::Function* mirFn = findMirFnMut(*mirMod, *ilFn);
        REQUIRE(ilFn != nullptr);
        REQUIRE(mirFn != nullptr);
        auto goodCert = check::proveIlToBrassMirEquivCertified(postMod, *ilFn, *mirFn, opts);
        REQUIRE(goodCert.is_equivalent());

        bool mutated = false;
        for (const auto& bbp : mirFn->blocks()) {
            for (brass::Instruction* inst = bbp->head(); inst; inst = inst->next()) {
                if (inst->opcode() == brass::Opcode::mul) {
                    inst->set_opcode(brass::Opcode::add);
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        CHECK(check::proveIlToBrassMirEquivCertified(postMod, *ilFn, *mirFn, opts).equiv.is_counterexample());
        std::string err;
        CHECK_FALSE(check::verifyIlToBrassMirCertificate(postMod, *ilFn, *mirFn, goodCert, opts, &err));
        CHECK_FALSE(err.empty());
    }

    // Negative test 2: JS `a * 0` produces `-0.0` for `a < 0`, so MUST NOT equal `+0` under SameValue!
    {
        il::Module mulZeroMod, constZeroMod;
        REQUIRE(lowerSourceToIl("function z(a) { return a * 0; }", mulZeroMod));
        REQUIRE(lowerSourceToIl("function z(a) { return 0; }", constZeroMod));
        const il::Function* fMul = findIlFn(mulZeroMod, "z");
        const il::Function* fZero = findIlFn(constZeroMod, "z");
        REQUIRE(fMul != nullptr);
        REQUIRE(fZero != nullptr);
        auto cex = check::proveIlPassEquivCertified(mulZeroMod, *fMul, constZeroMod, *fZero, opts);
        CHECK(cex.equiv.is_counterexample());
    }

    // Negative test 3: Full 32-bit `(a * b) | 0` can exceed 2^53 (IEEE-754 f64 rounds low bits, e.g.
    // (2^27 + 1) * (2^27 + 1) drops bit 0), so comparing it against exact 32-bit integer `mul.i32(a, b)`
    // in Brass MIR MUST NOT prove equivalent (would falsely pass if evalFloatToInt32Node fast-pathed i32*i32!).
    {
        il::Module mFull;
        REQUIRE(lowerSourceToIl("function m32(a, b) { return ((a | 0) * (b | 0)) | 0; }", mFull));
        const il::Function* fFull = findIlFn(mFull, "m32");
        REQUIRE(fFull != nullptr);

        brass::Module imulMod("exact_imul32");
        const size_t fs = fFull->firstSourceParam();
        std::vector<brass::Type> pts(fFull->params.size(), brass::Type::i64());
        pts[fs] = brass::Type::i32();
        pts[fs + 1] = brass::Type::i32();
        brass::Function* imulFn = imulMod.create_function("m32", brass::Type::i32(), pts);
        {
            brass::Builder b(*imulFn);
            brass::BasicBlock* bb0 = b.append_block("entry");
            std::vector<brass::Value*> ps;
            for (brass::Type pt : pts) ps.push_back(b.add_block_param(bb0, pt));
            b.position_at_end(bb0);
            b.build_ret(b.build_mul(ps[fs], ps[fs + 1]));
        }
        auto resImul = check::proveIlToBrassMirEquivCertified(mFull, *fFull, *imulFn, opts);
        CHECK_FALSE(resImul.is_equivalent());
    }
}

#if defined(BRONZE_CLI_PATH)
namespace {

struct ScopedCliTempDir {
    std::filesystem::path path;
    explicit ScopedCliTempDir(const std::string& tag) {
        static std::atomic<uint64_t> counter{0};
#if defined(_WIN32)
        const uint64_t pid = static_cast<uint64_t>(_getpid());
#else
        const uint64_t pid = static_cast<uint64_t>(getpid());
#endif
        path = std::filesystem::temp_directory_path() /
               ("bronze_vl_" + tag + "_" + std::to_string(pid) + "_" +
                std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        REQUIRE(!ec);
    }
    ~ScopedCliTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string quoteCliArg(const std::string& s) {
#if defined(_WIN32)
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
#else
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
#endif
}

int runCliExit(std::string cmd) {
#if defined(_WIN32)
    cmd = "\"" + cmd + " >NUL 2>&1\"";
#else
    cmd += " >/dev/null 2>&1";
#endif
    int rc = std::system(cmd.c_str());
    if (rc < 0) return -1;
#if !defined(_WIN32)
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
#else
    return rc;
#endif
}

}  // namespace

TEST_CASE("Formal Bronze CLI: verify-lowering exports certified LRAT proof bundles and fails closed on errors") {
    ScopedCliTempDir tmp("cli");
    auto jsFile = tmp.path / "sample.js";
    auto unsupFile = tmp.path / "unsup.js";
    auto bundleDir = tmp.path / "bundle";
    auto jsonOutFile = tmp.path / "report.json";
    {
        std::ofstream f(jsFile, std::ios::binary);
        REQUIRE(f.is_open());
        f << "function clamp(a, b) { const x = a | 0, y = b | 0; return x < y ? x : y; }\n"
             "function mix(a, b) { return ((a | 0) ^ ((b | 0) >>> 1)) | 0; }\n"
             "function mul_scale(a, b) { const x = a & 0xFFFF, y = b & 0xFFFF; return (x * y) + (a * 3); }\n";
    }
    {
        std::ofstream f(unsupFile, std::ios::binary);
        REQUIRE(f.is_open());
        f << "function bad() { return 'non_primitive_string_literal'; }\n";
    }

    const std::string cli = quoteCliArg(BRONZE_CLI_PATH);

    // 1) Full certified lowering + LRAT proof bundle export
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) +
                        " --mir-opts --emit-proof-bundle=" + quoteCliArg(bundleDir.string())),
             0);
    REQUIRE(std::filesystem::exists(bundleDir / "manifest.json"));
    std::string manifestText;
    {
        std::ifstream mf(bundleDir / "manifest.json", std::ios::binary);
        std::ostringstream ss;
        ss << mf.rdbuf();
        manifestText = ss.str();
    }
    CHECK(manifestText.find("\"format\": \"brass-proof-bundle-v1\"") != std::string::npos);
    CHECK(manifestText.find("\"stage\": \"bronze_il_pass\"") != std::string::npos);
    CHECK(manifestText.find("\"stage\": \"bronze_il_to_brass_mir\"") != std::string::npos);
    CHECK(manifestText.find("\"cert_kind\": \"LratSatProof\"") != std::string::npos);

    // 2) Filtered --fn + --domain + --json produces valid JSON summary
    {
        std::string cmd = cli + " verify-lowering " + quoteCliArg(jsFile.string()) +
                          " --fn clamp --domain -100:100 --json > " + quoteCliArg(jsonOutFile.string()) +
                          " 2>/dev/null";
#if defined(_WIN32)
        cmd = "\"" + cli + " verify-lowering " + quoteCliArg(jsFile.string()) +
              " --fn clamp --domain -100:100 --json > " + quoteCliArg(jsonOutFile.string()) + " 2>NUL\"";
#endif
        int rc = std::system(cmd.c_str());
#if !defined(_WIN32)
        CHECK_EQ(WIFEXITED(rc) ? WEXITSTATUS(rc) : -1, 0);
#else
        CHECK_EQ(rc, 0);
#endif
        std::ifstream jf(jsonOutFile, std::ios::binary);
        std::ostringstream ss;
        ss << jf.rdbuf();
        const std::string j = ss.str();
        CHECK(j.find("\"ok\":true") != std::string::npos);
        CHECK(j.find("\"name\":\"clamp\"") != std::string::npos);
        CHECK(j.find("\"ilMirRechecked\":true") != std::string::npos);
    }

    // 3) Failing file invalidates pre-existing manifest.json and exits 1
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(unsupFile.string()) +
                        " --emit-proof-bundle=" + quoteCliArg(bundleDir.string())),
             1);
    CHECK_FALSE(std::filesystem::exists(bundleDir / "manifest.json"));

    // 4) Invalid CLI options fail closed with exit 1, and --json emits valid JSON on early errors
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --fn nonexistent"), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --fn \"\""), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --fn clamp --fn mix"), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --domain 50:10"), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --domain 0:10 --domain 0:20"), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --emit-proof-bundle="), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --emit-proof-bundle --json"), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering " + quoteCliArg(jsFile.string()) + " --unknown-flag"), 1);
    CHECK_EQ(runCliExit(cli + " verify-lowering --help"), 0);
    {
        auto errJsonFile = tmp.path / "err.json";
        std::string cmd = cli + " verify-lowering " + quoteCliArg((tmp.path / "missing.js").string()) +
                          " --json > " + quoteCliArg(errJsonFile.string()) + " 2>/dev/null";
#if defined(_WIN32)
        cmd = "\"" + cli + " verify-lowering " + quoteCliArg((tmp.path / "missing.js").string()) +
              " --json > " + quoteCliArg(errJsonFile.string()) + " 2>NUL\"";
#endif
        int rc = std::system(cmd.c_str());
#if !defined(_WIN32)
        CHECK_EQ(WIFEXITED(rc) ? WEXITSTATUS(rc) : -1, 1);
#else
        CHECK_EQ(rc, 1);
#endif
        std::ifstream jf(errJsonFile, std::ios::binary);
        std::ostringstream ss;
        ss << jf.rdbuf();
        const std::string j = ss.str();
        CHECK(j.find("\"ok\":false") != std::string::npos);
        CHECK(j.find("\"error\":") != std::string::npos);
    }
}
#endif
