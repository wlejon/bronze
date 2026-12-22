#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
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

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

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
