// M46: End-to-end 3-stage certified translation validation (JS AST == Unopt Bronze IL
// == Opt Bronze IL == Brass MIR) for TypedArrays (Int32Array, Uint32Array, Float32Array,
// Uint8Array) and bounded loops, including in-place writes, read-after-write, conditional
// element mutations, multi-array kernels, and negative/mutation/forged-cert soundness checks.

#include <doctest/doctest.h>

#include "check/prove_equiv.h"
#include "check/prove_il_mir_equiv.h"
#include "check/prove_js_il_equiv.h"
#include "codegen-brass/il_to_brass_ast.h"
#include "codegen-brass/il2mir/il_translator.h"
#include "codegen-brass/module_tables.h"
#include "il/verifier.h"
#include "opt/pipeline/pipeline.h"
#include "support/diagnostics.h"

#include <brass/mir/instruction.hpp>
#include <brass/mir/module.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace bronze;

namespace {

const il::Function* findIlFnM46(const il::Module& mod, std::string_view name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

il::Function* findIlFnMutM46(il::Module& mod, std::string_view name) {
    for (auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

bool lowerSourceM46(std::string_view src, il::Module& outMod) {
    std::string err;
    if (!check::lowerSingleSourceForEquiv(src, "typed_array_tv_m46.js", outMod, &err)) {
        INFO("IL lowering failed: " << err);
        return false;
    }
    DiagnosticSink diags;
    return il::verify(outMod, diags);
}

bool optimizeIlM46(il::Module& mod) {
    DiagnosticSink diags;
    opt::OptimizeOptions opts;
    opts.verify = true;
    opts.diags = &diags;
    opts.hoistLoops = true;
    opts.maxRounds = 3;
    return opt::optimizeModule(mod, nullptr, opts).ok;
}

std::unique_ptr<brass::Module> translateToMirM46(const il::Module& ilMod, bool enableMirOpts) {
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
    codegen::setModuleTables(topts, ilMod);
    brass::DiagnosticReporter diag;
    il2mir::TranslationResult tr = il2mir::translate_bronze_ast(ast, topts, &diag);
    REQUIRE_MESSAGE(tr.success, tr.error_message.c_str());
    REQUIRE(tr.module != nullptr);
    return std::move(tr.module);
}

const brass::Function* findMirFnM46(const brass::Module& mirMod, const il::Function& ilFn) {
    if (const brass::Function* f = mirMod.get_function(ilFn.name)) return f;
    if (!ilFn.displayName.empty()) {
        if (const brass::Function* f = mirMod.get_function(ilFn.displayName)) return f;
    }
    return nullptr;
}

void verifyFull3StageTypedArray(std::string_view src,
                                std::string_view fnName,
                                const check::CertifiedIlTvOptions& opts,
                                bool enableMirOpts = true) {
    il::Module preMod;
    REQUIRE(lowerSourceM46(src, preMod));
    il::Module postMod = preMod;
    REQUIRE(optimizeIlM46(postMod));
    auto mirMod = translateToMirM46(postMod, enableMirOpts);

    const il::Function* preFn = findIlFnM46(preMod, fnName);
    const il::Function* postFn = findIlFnM46(postMod, fnName);
    REQUIRE(preFn != nullptr);
    REQUIRE(postFn != nullptr);
    const brass::Function* mirFn = findMirFnM46(*mirMod, *postFn);
    REQUIRE(mirFn != nullptr);

    // Stage 1: JS AST == Unopt Bronze IL
    auto jsCert = check::proveJsSourceToIlEquivCertified(src, preMod, *preFn, opts);
    INFO("Stage 1 diagnostic: " << jsCert.equiv.diagnostic);
    CHECK(jsCert.is_equivalent());
    CHECK(jsCert.independently_verified);
    std::string err1;
    CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(src, preMod, *preFn, jsCert, opts, &err1), err1);

    // Stage 2: Unopt Bronze IL == Opt Bronze IL
    auto passCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
    INFO("Stage 2 diagnostic: " << passCert.equiv.diagnostic);
    CHECK(passCert.is_equivalent());
    CHECK(passCert.independently_verified);
    std::string err2;
    CHECK_MESSAGE(check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, passCert, opts, &err2), err2);

    // Stage 3: Opt Bronze IL == Brass MIR
    auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
    INFO("Stage 3 diagnostic: " << mirCert.equiv.diagnostic);
    CHECK(mirCert.is_equivalent());
    CHECK(mirCert.independently_verified);
    std::string err3;
    CHECK_MESSAGE(check::verifyIlToBrassMirCertificate(postMod, *postFn, *mirFn, mirCert, opts, &err3), err3);
}

}  // namespace

TEST_CASE("M46: 3-stage certified Int32Array bounded loop sum and in-place scale") {
    const std::string src = R"JS(
        function sumI32(arr) {
            let acc = 0;
            for (let i = 0; i < arr.length; i++) {
                acc = (acc + arr[i]) | 0;
            }
            return acc;
        }
        function addConstI32(arr, delta) {
            const d = delta | 0;
            for (let i = 0; i < arr.length; i++) {
                arr[i] = (arr[i] + d) | 0;
            }
            return arr[0] + arr[arr.length - 1];
        }
    )JS";

    check::CertifiedIlTvOptions opts1;
    opts1.floatMode = true;
    opts1.loopUnrollBound = 6;
    opts1.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 4}};
    verifyFull3StageTypedArray(src, "sumI32", opts1);

    check::CertifiedIlTvOptions opts2;
    opts2.floatMode = true;
    opts2.loopUnrollBound = 6;
    opts2.domainMin = -1000;
    opts2.domainMax = 1000;
    opts2.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 3}};
    verifyFull3StageTypedArray(src, "addConstI32", opts2);
}

TEST_CASE("M46: 3-stage certified Uint8Array, Uint32Array, and Float32Array kernels") {
    const std::string src = R"JS(
        function xorU8(buf, mask) {
            const m = mask & 255;
            for (let i = 0; i < buf.length; i++) {
                buf[i] = buf[i] ^ m;
            }
            return buf[0] + buf[1];
        }
        function mixU32(a) {
            const x = a[0] >>> 1;
            const y = a[1] >>> 2;
            a[1] = (x + y) >>> 0;
            return a[1];
        }
        function axpyF32(dst, src) {
            for (let i = 0; i < dst.length; i++) {
                dst[i] = dst[i] + src[i];
            }
            return dst[0];
        }
        function condWriteI32(arr, flag) {
            if (flag > 0) {
                arr[0] = (arr[1] + 1) | 0;
            } else {
                arr[1] = (arr[0] - 1) | 0;
            }
            return arr[0];
        }
    )JS";

    check::CertifiedIlTvOptions u8Opts;
    u8Opts.floatMode = true;
    u8Opts.loopUnrollBound = 6;
    u8Opts.domainMin = 0;
    u8Opts.domainMax = 255;
    u8Opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Uint8, 4}};
    verifyFull3StageTypedArray(src, "xorU8", u8Opts);

    check::CertifiedIlTvOptions u32Opts;
    u32Opts.floatMode = true;
    u32Opts.loopUnrollBound = 4;
    u32Opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Uint32, 2}};
    verifyFull3StageTypedArray(src, "mixU32", u32Opts);

    check::CertifiedIlTvOptions f32Opts;
    f32Opts.floatMode = true;
    f32Opts.loopUnrollBound = 4;
    f32Opts.typedArrayParams = {
        {0, check::CertifiedTypedArrayKind::Float32, 2},
        {1, check::CertifiedTypedArrayKind::Float32, 2},
    };
    verifyFull3StageTypedArray(src, "axpyF32", f32Opts);

    check::CertifiedIlTvOptions condOpts;
    condOpts.floatMode = true;
    condOpts.loopUnrollBound = 4;
    condOpts.domainMin = -10;
    condOpts.domainMax = 10;
    condOpts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
    verifyFull3StageTypedArray(src, "condWriteI32", condOpts);
}

TEST_CASE("M46: TypedArray negative tests (OOB, mutated store not returned, MIR bug, escape)") {
    // 1. Out-of-bounds read must produce Counterexample on all 3 stages!
    {
        const std::string oobSrc = R"JS(
            function readOob(arr, idx) {
                return arr[idx];
            }
        )JS";
        il::Module preMod;
        REQUIRE(lowerSourceM46(oobSrc, preMod));
        il::Module postMod = preMod;
        REQUIRE(optimizeIlM46(postMod));
        auto mirMod = translateToMirM46(postMod, true);

        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.domainMin = 0;
        opts.domainMax = 4;  // idx=4 is OOB for length 4!
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 4}};

        const il::Function* preFn = findIlFnM46(preMod, "readOob");
        const il::Function* postFn = findIlFnM46(postMod, "readOob");
        const brass::Function* mirFn = findMirFnM46(*mirMod, *postFn);
        auto jsRes = check::proveJsSourceToIlEquivCertified(oobSrc, preMod, *preFn, opts);
        CHECK(jsRes.equiv.status == brass::verify::EquivStatus::Counterexample);
        auto mirRes = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
        CHECK(mirRes.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // 2. Silent buffer mutation (not returned!) must be caught by Stage 2 buffer comparison!
    {
        const std::string storeSrc = R"JS(
            function writeOnly(arr) {
                arr[0] = 7;
                arr[1] = 11;
                return 0;
            }
        )JS";
        il::Module preMod;
        REQUIRE(lowerSourceM46(storeSrc, preMod));
        il::Module mutatedMod = preMod;
        il::Function* mutFn = findIlFnMutM46(mutatedMod, "writeOnly");
        REQUIRE(mutFn != nullptr);
        bool mutated = false;
        for (auto& blk : mutFn->blocks) {
            for (auto& ins : blk.instructions) {
                if (ins.op == il::Op::ConstF64 && ins.immF64 == 11.0) {
                    ins.immF64 = 12.0;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);

        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
        const il::Function* preFn = findIlFnM46(preMod, "writeOnly");
        auto passRes = check::proveIlPassEquivCertified(preMod, *preFn, mutatedMod, *mutFn, opts);
        CHECK(passRes.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // 3. Mutated Brass MIR store constant must be caught by Stage 3 buffer comparison!
    {
        const std::string u8StoreSrc = R"JS(
            function writeU8(buf) {
                buf[0] = 42;
                return 0;
            }
        )JS";
        il::Module mod;
        REQUIRE(lowerSourceM46(u8StoreSrc, mod));
        REQUIRE(optimizeIlM46(mod));
        auto mirMod = translateToMirM46(mod, false);
        const il::Function* ilFn = findIlFnM46(mod, "writeU8");
        REQUIRE(ilFn != nullptr);
        brass::Function* mirFn = mirMod->get_function(ilFn->name);
        REQUIRE(mirFn != nullptr);
        bool mutated = false;
        for (auto& bbp : mirFn->blocks()) {
            for (brass::Instruction* ins = bbp->head(); ins; ins = ins->next()) {
                if (ins->opcode() == brass::Opcode::fconst_f64 && ins->imm_f64() == 42.0) {
                    ins->set_imm_f64(43.0);
                    mutated = true;
                    break;
                }
                if (ins->opcode() == brass::Opcode::iconst_i64 &&
                    static_cast<uint64_t>(ins->imm_i64()) == 0x4045000000000000ULL) {
                    ins->set_imm_i64(static_cast<int64_t>(0x4045800000000000ULL));
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);

        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Uint8, 2}};
        auto mirRes = check::proveIlToBrassMirEquivCertified(mod, *ilFn, *mirFn, opts);
        CHECK(mirRes.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    // 4. Escaping TypedArray handle (returned or added) must fail closed as Unsupported.
    {
        const std::string escSrc = R"JS(
            function escapeTa(arr) {
                return arr;
            }
        )JS";
        il::Module mod;
        REQUIRE(lowerSourceM46(escSrc, mod));
        const il::Function* fn = findIlFnM46(mod, "escapeTa");
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
        auto res = check::proveJsSourceToIlEquivCertified(escSrc, mod, *fn, opts);
        CHECK(res.equiv.status == brass::verify::EquivStatus::Unsupported);
    }
}

TEST_CASE("M46: TypedArray helper calls, rawNoRewrite mode, and forged certificate rejection") {
    // 1. Helper taking TypedArray parameter + conditional helper call across all 3 stages
    {
        const std::string helperSrc = R"JS(
            function bumpFirst(buf) {
                buf[0] = (buf[0] + 3) | 0;
                return buf[0];
            }
            function condHelper(arr, flag) {
                if (flag > 0) {
                    bumpFirst(arr);
                }
                return (arr[0] + arr[1]) | 0;
            }
        )JS";
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.loopUnrollBound = 4;
        opts.domainMin = -10;
        opts.domainMax = 10;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
        verifyFull3StageTypedArray(helperSrc, "condHelper", opts);
    }

    // 2. rawNoRewrite = true + forged certificate rejection on all 3 stages
    {
        const std::string rawSrc = R"JS(
            function rawPairU8(buf) {
                buf[0] = buf[0] ^ buf[1];
                return buf[0];
            }
        )JS";
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.rawNoRewrite = true;
        opts.loopUnrollBound = 4;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Uint8, 2}};

        il::Module preMod;
        REQUIRE(lowerSourceM46(rawSrc, preMod));
        il::Module postMod = preMod;
        REQUIRE(optimizeIlM46(postMod));
        auto mirMod = translateToMirM46(postMod, true);
        const il::Function* preFn = findIlFnM46(preMod, "rawPairU8");
        const il::Function* postFn = findIlFnM46(postMod, "rawPairU8");
        const brass::Function* mirFn = findMirFnM46(*mirMod, *postFn);

        auto jsCert = check::proveJsSourceToIlEquivCertified(rawSrc, preMod, *preFn, opts);
        auto passCert = check::proveIlPassEquivCertified(preMod, *preFn, postMod, *postFn, opts);
        auto mirCert = check::proveIlToBrassMirEquivCertified(postMod, *postFn, *mirFn, opts);
        INFO("rawPairI32 mirCert: " << mirCert.equiv.diagnostic);
        CHECK(jsCert.is_equivalent());
        CHECK(passCert.is_equivalent());
        CHECK(mirCert.is_equivalent());
        CHECK(jsCert.constructed_without_rewrites);
        CHECK(passCert.constructed_without_rewrites);
        CHECK(mirCert.constructed_without_rewrites);

        // Corrupt certificate digests and verify zero-SAT recheck rejects every stage!
        jsCert.query_smt2_sha256.bytes[0] ^= 0xFF;
        passCert.query_smt2_sha256.bytes[0] ^= 0xFF;
        mirCert.query_smt2_sha256.bytes[0] ^= 0xFF;
        std::string err;
        CHECK(!check::verifyJsSourceToIlCertificate(rawSrc, preMod, *preFn, jsCert, opts, &err));
        CHECK(!check::verifyIlPassCertificate(preMod, *preFn, postMod, *postFn, passCert, opts, &err));
        CHECK(!check::verifyIlToBrassMirCertificate(postMod, *postFn, *mirFn, mirCert, opts, &err));
    }

    // 3. Regression tests for adversarial review C1/C2/M2:
    //    (a) C1: multi-return I32 helper mutation must produce Counterexample (never false UNSAT).
    {
        const std::string multiRetSrc = R"JS(
            function pickIdx(flag) {
                if (flag > 0) return 1;
                return 0;
            }
            function usePick(arr, flag) {
                const k = pickIdx(flag) | 0;
                return arr[k];
            }
        )JS";
        il::Module preMod;
        REQUIRE(lowerSourceM46(multiRetSrc, preMod));
        il::Module mutMod = preMod;
        il::Function* pickMut = findIlFnMutM46(mutMod, "pickIdx");
        REQUIRE(pickMut != nullptr);
        bool mutated = false;
        for (auto& blk : pickMut->blocks) {
            for (auto& ins : blk.instructions) {
                if ((ins.op == il::Op::ConstF64 && ins.immF64 == 0.0) ||
                    (ins.op == il::Op::ConstI32 && ins.immI32 == 0)) {
                    if (ins.op == il::Op::ConstF64) ins.immF64 = 1.0;
                    else ins.immI32 = 1;
                    mutated = true;
                    break;
                }
            }
            if (mutated) break;
        }
        REQUIRE(mutated);
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.domainMin = -5;
        opts.domainMax = 5;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
        auto passRes = check::proveIlPassEquivCertified(
            preMod, *findIlFnM46(preMod, "usePick"), mutMod, *findIlFnM46(mutMod, "usePick"), opts);
        CHECK(passRes.equiv.status == brass::verify::EquivStatus::Counterexample);
    }

    //    (b) C2: TypedArray function containing `throw` must fail closed as Unsupported.
    {
        const std::string throwSrc = R"JS(
            function mutateAndThrow(arr, x) {
                arr[0] = 1;
                if (x < 0) throw 1;
                return arr[0];
            }
        )JS";
        il::Module mod;
        REQUIRE(lowerSourceM46(throwSrc, mod));
        const il::Function* fn = findIlFnM46(mod, "mutateAndThrow");
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.domainMin = -5;
        opts.domainMax = 5;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
        auto passRes = check::proveIlPassEquivCertified(mod, *fn, mod, *fn, opts);
        CHECK(passRes.equiv.status == brass::verify::EquivStatus::Unsupported);
    }

    //    (c) M2: Storing NaN into Int32Array must return Unknown (ta_value_range), NOT false Counterexample.
    {
        const std::string nanStoreSrc = R"JS(
            function storeNan(arr) {
                arr[0] = NaN;
                return arr[0];
            }
        )JS";
        il::Module mod;
        REQUIRE(lowerSourceM46(nanStoreSrc, mod));
        const il::Function* fn = findIlFnM46(mod, "storeNan");
        check::CertifiedIlTvOptions opts;
        opts.floatMode = true;
        opts.typedArrayParams = {{0, check::CertifiedTypedArrayKind::Int32, 2}};
        auto jsRes = check::proveJsSourceToIlEquivCertified(nanStoreSrc, mod, *fn, opts);
        CHECK(jsRes.equiv.status == brass::verify::EquivStatus::Unknown);
    }
}

TEST_CASE("Certified TV: a function is proven beside object literals, methods and computed reads") {
    const std::string src = R"JS(
        const table = { a: 1, b: 2 };
        class P { constructor(x) { this.x = x; } get() { return this.x; } }
        function read(o, k) { return o[k] + new P(3).get(); }
        console.log(read(table, 'a'));
        function mix(x, y) { return ((x | 0) ^ (y | 0)) & 255; }
    )JS";
    il::Module pre;
    REQUIRE(lowerSourceM46(src, pre));
    REQUIRE_FALSE(pre.objectLiterals.empty());
    il::Module post = pre;
    REQUIRE(optimizeIlM46(post));
    const auto mir = translateToMirM46(post, false);
    const il::Function* fn = findIlFnM46(post, "mix");
    REQUIRE(fn != nullptr);
    const brass::Function* mirFn = findMirFnM46(*mir, *fn);
    REQUIRE(mirFn != nullptr);
    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    const auto res = check::proveIlToBrassMirEquivCertified(post, *fn, *mirFn, opts);
    CHECK_MESSAGE(res.is_equivalent(), res.equiv.diagnostic);
}

TEST_CASE("Certified TV: a coroutine body is unsupported, not a counterexample") {
    il::Module mod;
    REQUIRE(lowerSourceM46("const f = async (x) => 7; f(1);", mod));
    const auto mir = translateToMirM46(mod, false);
    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    size_t bodies = 0;
    for (const il::Function& fn : mod.functions) {
        if (!fn.isCoroutineBody()) continue;
        ++bodies;
        const brass::Function* mirFn = findMirFnM46(*mir, fn);
        REQUIRE(mirFn != nullptr);
        const auto res = check::proveIlToBrassMirEquivCertified(mod, fn, *mirFn, opts);
        CHECK(res.equiv.status == brass::verify::EquivStatus::Unsupported);
    }
    CHECK_EQ(bodies, 1);
}
