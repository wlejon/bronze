#include <doctest/doctest.h>

#include "abi/bronze_abi.h"
#include "check/package_audit.h"
#include "check/prove_equiv.h"
#include "check/prove_js_il_equiv.h"
#include "il/verifier.h"
#include "lex/lexer.h"
#include "lower/lower.h"
#include "opt/pipeline/pipeline.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

#include <brass/verify/sat_proof.hpp>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace bronze;

namespace {

const il::Function* findIlFn(const il::Module& mod, std::string_view name) {
    for (const auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

il::Function* findIlFnMut(il::Module& mod, std::string_view name) {
    for (auto& f : mod.functions) {
        if (!f.isExternal && !f.isEntryPoint && (f.name == name || f.displayName == name)) return &f;
    }
    return nullptr;
}

void writeFile(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.is_open());
    ofs << content;
}

}  // namespace

TEST_CASE("A coroutine body's loops that never suspend are functions of their own") {
    const char* src = R"JS(
async function plain(a) { await a; let s = 0; for (let i = 0; i < a.length; i++) for (let j = 0; j < i; j++) s += a[i]; return s; }
async function awaits(a) { for (let i = 0; i < a.length; i++) { await a[i]; for (let j = 0; j < i; j++) a[j] = i; } }
function* yields(n) { for (let i = 0; i < n; i++) yield i; }
function ordinary(a) { let s = 0; for (const v of a) s += v; return s; }
plain([1]); awaits([1]); yields(1); ordinary([1]);
)JS";
    SourceSet sources;
    const auto& buf = sources.add("loops.js", src);
    DiagnosticSink diags;
    auto toks = Lexer(buf, diags).lex();
    const auto ast = Parser(std::move(toks), diags).parseModule("loops.js");
    REQUIRE(ast);
    const auto inferred = types::inferModule(*ast, diags);
    REQUIRE(inferred);
    const auto module = lower::lowerModule(*ast, diags, &*inferred, nullptr, &sources);
    REQUIRE(module);
    CHECK(il::verify(*module, diags));
    std::vector<std::string> parts;
    for (const auto& f : module->functions) {
        if ((f.descFlags & BRONZE_FN_DESC_PART) != 0) parts.push_back(f.name);
    }
    // The outermost that can go: the nest whole, and only the inner loop
    // where the outer one awaits.
    CHECK(parts == std::vector<std::string>{"plain.body.loop0", "awaits.body.loop0"});
}

TEST_CASE("Certified JS-AST -> Bronze IL lowering equivalence: control flow and coercions") {
    const char* src = R"JS(
function branch_and_shadow(a, b) {
    let x = a | 0;
    let y = b | 0;
    let acc = 0;
    if (x < y) {
        let x = (y - a) | 0;
        acc = (x + 3) | 0;
    } else if (x === y) {
        acc = (~x) | 0;
    } else {
        acc = (x ^ (y >>> 1)) | 0;
    }
    return (acc + x) | 0;
}

function switch_fallthrough_and_default(a, b) {
    const k = a & 3;
    let r = b | 0;
    switch (k) {
        case 0:
            r += 10;
        case 1:
            r ^= 5;
            break;
        default:
            r -= 7;
            break;
        case 2:
            r = (r << 1) | 0;
            break;
    }
    return r | 0;
}

function short_circuit_and_coercions(a, b) {
    const x = a | 0;
    const y = b | 0;
    const picked = (x && y) || (x === 0 ? 1 : 2);
    const negBool = !x;
    const dblNeg = !!y;
    const nullishZero = (0 ?? 99);
    const nullishNull = (null ?? 42);
    const nullishUndef = (undefined ?? 7);
    const eqLoose = (null == undefined);
    const coerced = (+negBool) + (+dblNeg) + (+eqLoose);
    return ((picked | 0) + nullishZero + nullishNull + nullishUndef + coerced) | 0;
}

function bounded_loops_and_assign(a) {
    let x = a & 7;
    let sum = 0;
    for (let i = 0; i < 4; ++i) {
        if (i === 2) continue;
        sum = (sum + x + i) | 0;
    }
    let k = 0;
    while (k < 3) {
        if (k === 2) break;
        sum = (sum + k++) | 0;
    }
    let m = 0;
    do {
        sum ^= m;
        m += 1;
    } while (m < 2);
    return sum | 0;
}

function logical_assign_and_neg_zero(a, b) {
    let x = a | 0;
    let y = b | 0;
    x ||= 5;
    y &&= (y + 1) | 0;
    let z = null;
    z ??= 11;
    return -((x + y + z) | 0);
}
)JS";

    il::Module mod;
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(src, "js_il_tv_suite.js", mod, &err), err);
    DiagnosticSink diags;
    REQUIRE(il::verify(mod, diags));

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -10000;
    opts.domainMax = 10000;

    const char* fns[] = {
        "branch_and_shadow",
        "switch_fallthrough_and_default",
        "short_circuit_and_coercions",
        "bounded_loops_and_assign",
        "logical_assign_and_neg_zero",
    };

    for (const char* name : fns) {
        const il::Function* fn = findIlFn(mod, name);
        REQUIRE(fn != nullptr);
        auto cert = check::proveJsSourceToIlEquivCertified(src, mod, *fn, opts);
        INFO("function=" << name << " diag=" << cert.equiv.diagnostic);
        CHECK(cert.is_equivalent());
        CHECK(cert.independently_verified);
        std::string zerr;
        CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(src, mod, *fn, cert, opts, &zerr), zerr);
    }
}

TEST_CASE("Certified JS-AST -> Bronze IL negative mutation and fail-closed checks") {
    const char* src = R"JS(
function add_one(a) {
    const x = a | 0;
    return (x + 1) | 0;
}
function unbounded_loop(a) {
    let x = a | 0;
    let s = 0;
    for (let i = 0; i < x; ++i) s = (s + 1) | 0;
    return s | 0;
}
function uses_obj(a) {
    const o = { v: a | 0 };
    return o.v;
}
)JS";

    il::Module mod;
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(src, "js_il_neg.js", mod, &err), err);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;

    // 1. Mutating an IL constant must be caught as Counterexample (never ProvenEquivalent).
    il::Module mutated = mod;
    il::Function* mfn = findIlFnMut(mutated, "add_one");
    REQUIRE(mfn != nullptr);
    bool mutatedConst = false;
    for (auto& blk : mfn->blocks) {
        for (auto& inst : blk.instructions) {
            if (inst.op == il::Op::ConstF64 && inst.immF64 == 1.0) {
                inst.immF64 = 2.0;
                mutatedConst = true;
                break;
            }
            if (inst.op == il::Op::ConstI32 && inst.immI32 == 1) {
                inst.immI32 = 2;
                mutatedConst = true;
                break;
            }
        }
        if (mutatedConst) break;
    }
    REQUIRE(mutatedConst);
    auto badCert = check::proveJsSourceToIlEquivCertified(src, mutated, *mfn, opts);
    CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
    CHECK(!badCert.is_equivalent());

    // 2. Unbounded loop exceeding unroll bound must NOT claim ProvenEquivalent.
    const il::Function* ufn = findIlFn(mod, "unbounded_loop");
    REQUIRE(ufn != nullptr);
    auto unbCert = check::proveJsSourceToIlEquivCertified(src, mod, *ufn, opts);
    CHECK(!unbCert.is_equivalent());

    // 3. Unsupported object allocation must fail closed as Unsupported.
    const il::Function* ofn = findIlFn(mod, "uses_obj");
    REQUIRE(ofn != nullptr);
    auto objCert = check::proveJsSourceToIlEquivCertified(src, mod, *ofn, opts);
    CHECK(objCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    CHECK(!objCert.is_equivalent());

    // 4. Forging/tampering a valid certificate must fail zero-SAT recheck.
    const il::Function* goodFn = findIlFn(mod, "add_one");
    REQUIRE(goodFn != nullptr);
    auto goodCert = check::proveJsSourceToIlEquivCertified(src, mod, *goodFn, opts);
    REQUIRE(goodCert.is_equivalent());
    auto tampered = goodCert;
    REQUIRE(!tampered.vcs.empty());
    tampered.vcs[0].vc_smt2_sha256.bytes[0] ^= 0xffu;
    std::string zerr;
    CHECK(!check::verifyJsSourceToIlCertificate(src, mod, *goodFn, tampered, opts, &zerr));
    CHECK(!zerr.empty());

    // 5. TDZ shadowing & cross-case switch let MUST fail closed (never silently read outer/other-case binding).
    const char* tdzSrc = R"JS(
function self_ref_tdz(a) {
    let x = a | 0;
    { let x = x + 1; return x; }
}
function use_before_decl_tdz(a) {
    let x = a | 0;
    { let y = x; let x = 2; return y; }
}
function switch_tdz(a) {
    switch (a | 0) {
        case 0: let v = 42; break;
        case 1: return v;
    }
    return 0;
}
)JS";
    il::Module tdzMod;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(tdzSrc, "tdz.js", tdzMod, &err), err);
    for (const char* name : {"self_ref_tdz", "use_before_decl_tdz", "switch_tdz"}) {
        const il::Function* fn = findIlFn(tdzMod, name);
        REQUIRE(fn != nullptr);
        auto tdzCert = check::proveJsSourceToIlEquivCertified(tdzSrc, tdzMod, *fn, opts);
        INFO("tdz fn=" << name << " diag=" << tdzCert.equiv.diagnostic);
        CHECK(!tdzCert.is_equivalent());
        CHECK(tdzCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    }

    // 6. !floatMode must fail closed (never coerce undefined -> 0 or cast huge doubles).
    check::CertifiedIlTvOptions intOpts = opts;
    intOpts.floatMode = false;
    auto intCert = check::proveJsSourceToIlEquivCertified(src, mod, *goodFn, intOpts);
    CHECK(intCert.equiv.status == brass::verify::EquivStatus::Unsupported);
    CHECK(!intCert.is_equivalent());
}

TEST_CASE("Certified JS-AST -> Bronze IL: pure Math.* intrinsics and pure top-level helper calls") {
    const char* src = R"JS(
function helper_mix(x, y) {
    const p = Math.imul(x | 0, y | 0);
    return (p ^ Math.clz32(p)) | 0;
}

function clamp_abs_sign(a, b) {
    const ab = Math.abs(a);
    const clamped = Math.max(Math.min(ab, 200, b + 50), -200);
    return clamped + Math.sign(b);
}

function rounding_fractional(a) {
    const half = (a - 0.5) * 0.5;
    const f = Math.fround(half);
    const t = Math.trunc(half);
    const fl = Math.floor(half);
    const cl = Math.ceil(half);
    const rd = Math.round(half);
    return f + t + fl + cl + rd;
}

function math_signed_zero_and_arity(a, b) {
    const negZeroA = Math.round(-0.5);
    const negZeroB = Math.ceil(-0.5);
    const negZeroC = Math.trunc(-0.5);
    const minZ = Math.min(-0, +0);
    const maxZ = Math.max(-0, +0);
    const sgnZ = Math.sign(-0);
    const absZ = Math.abs(-0);
    const zMin = Math.min() === Infinity ? 1 : 0;
    const zMax = Math.max() === -Infinity ? 1 : 0;
    const zAbs = Math.abs() !== Math.abs() ? 1 : 0;
    const zClz = Math.clz32();
    const zImul = Math.imul();
    const oneBool = Math.min(true);
    const oneUndef = Math.min(undefined);
    const oneUndefNan = oneUndef !== oneUndef ? 1 : 0;
    const tri = Math.min(a, b, 50) + Math.max(a, b, -50);
    return (1 / negZeroA === -Infinity ? 1 : 0) +
           (1 / negZeroB === -Infinity ? 2 : 0) +
           (1 / negZeroC === -Infinity ? 4 : 0) +
           (1 / minZ === -Infinity ? 8 : 0) +
           (1 / maxZ === Infinity ? 16 : 0) +
           (1 / sgnZ === -Infinity ? 32 : 0) +
           (1 / absZ === Infinity ? 64 : 0) +
           zMin + zMax + zAbs + zClz + zImul + oneBool + oneUndefNan + tri;
}

function caller_with_helpers_and_math(a, b) {
    let acc = helper_mix(a, b);
    const extra = helper_mix(a + 1, b - 1, 999);
    const nanCheck = Math.min(NaN, a);
    const isNanNum = nanCheck !== nanCheck ? 1 : 0;
    const coerced = Math.abs(true) + Math.abs(null) + Math.imul(a);
    return ((acc + extra + isNanNum + coerced) | 0);
}

function call_missing_arg_helper(a) {
    return helper_default_undef(a);
}

function helper_default_undef(x, y) {
    const fallback = y ?? 7;
    return ((x | 0) + (fallback | 0)) | 0;
}
)JS";

    il::Module mod;
    std::string err;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(src, "js_il_math_helper.js", mod, &err), err);
    DiagnosticSink diags;
    REQUIRE(il::verify(mod, diags));

    il::Module optMod = mod;
    DiagnosticSink optDiags;
    opt::OptimizeOptions optOpts;
    optOpts.verify = true;
    optOpts.diags = &optDiags;
    optOpts.maxRounds = 2;
    REQUIRE(opt::optimizeModule(optMod, nullptr, optOpts).ok);

    check::CertifiedIlTvOptions opts;
    opts.floatMode = true;
    opts.preferLratOnly = true;
    opts.retainSatProof = true;
    opts.domainMin = -1000;
    opts.domainMax = 1000;

    for (const char* name : {"helper_mix", "clamp_abs_sign", "rounding_fractional",
                             "math_signed_zero_and_arity", "caller_with_helpers_and_math",
                             "call_missing_arg_helper"}) {
        const il::Function* fn = findIlFn(mod, name);
        const il::Function* optFn = findIlFn(optMod, name);
        REQUIRE(fn != nullptr);
        REQUIRE(optFn != nullptr);
        auto cert = check::proveJsSourceToIlEquivCertified(src, mod, *fn, opts);
        INFO("Stage 1 function=" << name << " diag=" << cert.equiv.diagnostic);
        CHECK(cert.is_equivalent());
        CHECK(cert.independently_verified);
        std::string zerr;
        CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(src, mod, *fn, cert, opts, &zerr), zerr);

        auto passCert = check::proveIlPassEquivCertified(mod, *fn, optMod, *optFn, opts);
        INFO("Stage 2 function=" << name << " diag=" << passCert.equiv.diagnostic);
        CHECK(passCert.is_equivalent());
        CHECK(passCert.independently_verified);
        std::string perr;
        CHECK_MESSAGE(check::verifyIlPassCertificate(mod, *fn, optMod, *optFn, passCert, opts, &perr), perr);
    }

    // Negative 1: Mutating Math.min -> Math.max in IL must be caught as Counterexample in BOTH Stage 1 & Stage 2!
    {
        il::Module badMod = mod;
        uint32_t maxKey = UINT32_MAX;
        for (uint32_t i = 0; i < badMod.keyConstants.size(); ++i) {
            if (badMod.keyConstants[i] == "max") { maxKey = i; break; }
        }
        REQUIRE(maxKey != UINT32_MAX);
        il::Function* mfn = findIlFnMut(badMod, "clamp_abs_sign");
        const il::Function* origFn = findIlFn(mod, "clamp_abs_sign");
        REQUIRE(mfn != nullptr);
        REQUIRE(origFn != nullptr);
        bool swapped = false;
        for (auto& blk : mfn->blocks) {
            for (auto& inst : blk.instructions) {
                if (inst.op == il::Op::MethodCall && inst.keyIndex < badMod.keyConstants.size() &&
                    badMod.keyConstants[inst.keyIndex] == "min") {
                    inst.keyIndex = maxKey;
                    swapped = true;
                    break;
                }
            }
            if (swapped) break;
        }
        REQUIRE(swapped);
        auto badCert = check::proveJsSourceToIlEquivCertified(src, badMod, *mfn, opts);
        CHECK(badCert.equiv.status == brass::verify::EquivStatus::Counterexample);
        CHECK(!badCert.is_equivalent());

        auto badPassCert = check::proveIlPassEquivCertified(mod, *origFn, badMod, *mfn, opts);
        CHECK(badPassCert.equiv.status == brass::verify::EquivStatus::Counterexample);
        CHECK(!badPassCert.is_equivalent());
    }

    // Negative 2: Unpinned Math (`mathPinned = false`) must fail closed in BOTH Stage 1 & Stage 2!
    {
        il::Module unpinnedMod = mod;
        unpinnedMod.mathPinned = false;
        const il::Function* ufn = findIlFn(unpinnedMod, "clamp_abs_sign");
        REQUIRE(ufn != nullptr);
        CHECK(check::proveJsSourceToIlEquivCertified(src, unpinnedMod, *ufn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
        CHECK(check::proveIlPassEquivCertified(unpinnedMod, *ufn, unpinnedMod, *ufn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
    }

    // Negative 3: Recursion, local shadowing, and hoisted nested function/var after `return` MUST fail closed!
    const char* recSrc = R"JS(
function helper_local(x) { return x + 1; }
function fact(n) {
    const k = n | 0;
    return k <= 1 ? 1 : Math.imul(k, fact(k - 1));
}
function ping(n) { return n <= 0 ? 0 : pong(n - 1); }
function pong(n) { return n <= 0 ? 1 : ping(n - 1); }
function shadow_math_local(a) {
    const Math = { abs(x) { return 0; } };
    return Math.abs(a);
}
function shadow_helper_local(a) {
    const helper_local = 1;
    return helper_local(a);
}
function hoisted_fn_shadows_helper(a) {
    return helper_local(a);
    function helper_local(x) { return x + 2; }
}
function hoisted_fn_shadows_math(a) {
    return Math.abs(a);
    function Math() {}
}
function hoisted_var_shadows_math(a) {
    return Math.abs(a);
    { var Math = 0; }
}
)JS";
    il::Module recMod;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(recSrc, "rec.js", recMod, &err), err);
    for (const char* name : {"fact", "ping", "pong", "shadow_math_local", "shadow_helper_local",
                             "hoisted_fn_shadows_helper", "hoisted_fn_shadows_math",
                             "hoisted_var_shadows_math"}) {
        const il::Function* fn = findIlFn(recMod, name);
        REQUIRE(fn != nullptr);
        auto rCert = check::proveJsSourceToIlEquivCertified(recSrc, recMod, *fn, opts);
        INFO("fail-closed fn=" << name << " diag=" << rCert.equiv.diagnostic);
        CHECK(rCert.equiv.status == brass::verify::EquivStatus::Unsupported);
        CHECK(!rCert.is_equivalent());
    }

    // Negative 4: Top-level shadowing (`const Math`, `const NaN`, destructuring `const { NaN }`),
    // top-level mutation (`Math.abs = ...`), and re-export (`export ... from`) must fail closed!
    const char* topFailCases[][2] = {
        {"const Math = { abs(x) { return 0; } }; function f(a) { return Math.abs(a); }", "f"},
        {"const NaN = 1; function f(a) { return NaN; }", "f"},
        {"const { NaN } = { NaN: 42 }; function f(a) { return NaN; }", "f"},
        {"Math.abs = (x) => 0; function f(a) { return Math.abs(a); }", "f"},
    };
    for (const auto& tc : topFailCases) {
        il::Module m;
        REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(tc[0], "top_fail.js", m, &err), err);
        const il::Function* fn = findIlFn(m, tc[1]);
        REQUIRE(fn != nullptr);
        auto cert = check::proveJsSourceToIlEquivCertified(tc[0], m, *fn, opts);
        CHECK(cert.equiv.status == brass::verify::EquivStatus::Unsupported);
        CHECK(!cert.is_equivalent());
    }

    // Negative 5: Token escape (`Math.abs(Math)`, `return helper`) must fail closed in Stage 1 & 2.
    const char* tokenEscapeSrc = R"JS(
function h_tok(x) { return x | 0; }
function pass_math_arg(a) { return Math.abs(Math); }
function return_helper_ref(a) { return h_tok; }
)JS";
    il::Module tokMod;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(tokenEscapeSrc, "tok_escape.js", tokMod, &err), err);
    for (const char* name : {"pass_math_arg", "return_helper_ref"}) {
        const il::Function* tfn = findIlFn(tokMod, name);
        REQUIRE(tfn != nullptr);
        CHECK(check::proveJsSourceToIlEquivCertified(tokenEscapeSrc, tokMod, *tfn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
        CHECK(check::proveIlPassEquivCertified(tokMod, *tfn, tokMod, *tfn, opts).equiv.status ==
              brass::verify::EquivStatus::Unsupported);
    }

    // Negative 6: Integer-mode (`!floatMode`) whole-program proveModuleEquiv must NOT unsoundly
    // prove 0-arg `Math.abs() === 0` (ECMA-262 specifies NaN -> must fail closed as Unsupported).
    {
        il::Module zeroArgA, zeroArgB;
        REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv("function f(a) { return Math.abs(); }", "z1.js", zeroArgA, &err), err);
        REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv("function f(a) { return 0; }", "z2.js", zeroArgB, &err), err);
        auto rep = check::proveModuleEquiv(zeroArgA, zeroArgB);
        REQUIRE(rep.functions.size() == 1);
        CHECK(rep.functions[0].status != check::EquivStatus::Equivalent);
    }

    // Positive: Exported pure helpers + Stage 2 opt::optimizeModule + !floatMode fail-closed check.
    const char* exportSrc = R"JS(
export function exp_helper(x, y) {
    return Math.imul(x | 0, y | 0);
}
export function exp_caller(a, b) {
    return (exp_helper(a, b) + Math.clz32(a)) | 0;
}
)JS";
    il::Module expMod;
    REQUIRE_MESSAGE(check::lowerSingleSourceForEquiv(exportSrc, "exp_helper.js", expMod, &err), err);
    il::Module expOptMod = expMod;
    REQUIRE(opt::optimizeModule(expOptMod, nullptr, optOpts).ok);
    const il::Function* expFn = findIlFn(expMod, "exp_caller");
    const il::Function* expOptFn = findIlFn(expOptMod, "exp_caller");
    REQUIRE(expFn != nullptr);
    REQUIRE(expOptFn != nullptr);
    auto expCert = check::proveJsSourceToIlEquivCertified(exportSrc, expMod, *expFn, opts);
    CHECK(expCert.is_equivalent());
    std::string eerr;
    CHECK_MESSAGE(check::verifyJsSourceToIlCertificate(exportSrc, expMod, *expFn, expCert, opts, &eerr), eerr);

    auto expPassCert = check::proveIlPassEquivCertified(expMod, *expFn, expOptMod, *expOptFn, opts);
    CHECK(expPassCert.is_equivalent());
    CHECK_MESSAGE(check::verifyIlPassCertificate(expMod, *expFn, expOptMod, *expOptFn, expPassCert, opts, &eerr), eerr);

    check::CertifiedIlTvOptions noFloatOpts = opts;
    noFloatOpts.floatMode = false;
    CHECK(check::proveIlPassEquivCertified(expMod, *expFn, expOptMod, *expOptFn, noFloatOpts).equiv.status ==
          brass::verify::EquivStatus::Unsupported);
}

TEST_CASE("package_audit security hardening: path traversal, symlink escape, NaN detection, and CLI errors") {
    namespace fs = std::filesystem;
    const fs::path base = fs::temp_directory_path() / "bronze_pkg_audit_hardening_test";
    std::error_code ec;
    fs::remove_all(base, ec);

    const fs::path outsideJs = base / "outside_secret.js";
    const fs::path outsideDts = base / "outside_secret.d.ts";
    writeFile(outsideJs, "export function secretFn(x) { return x | 0; }\n");
    writeFile(outsideDts, "export declare function secretFn(x: number): number;\n");

    // 1. Package with traversal in package.json main/types and symlink escape in src/
    const fs::path evilPkg = base / "evil_pkg";
    writeFile(evilPkg / "package.json",
              "{\"name\":\"evil\",\"version\":\"1.0.0\",\"main\":\"../outside_secret.js\",\"types\":\"../outside_secret.d.ts\"}");
    writeFile(evilPkg / "index.js", "export function localOk(x) { return (x | 0) + 1; }\n");
    fs::create_directories(evilPkg / "src");
    fs::create_symlink(outsideJs, evilPkg / "src" / "escape.js", ec);

    std::string pkgName, pkgVer, discErr;
    std::vector<std::string> entries;
    std::map<std::string, check::FunctionDocMeta> docMeta;
    REQUIRE(check::discoverPackageAuditTarget(evilPkg.string(), pkgName, pkgVer, entries, docMeta, discErr));
    CHECK(entries.size() == 1);
    for (const std::string& e : entries) {
        CHECK(e.find("outside_secret") == std::string::npos);
        CHECK(e.find("escape.js") == std::string::npos);
    }
    CHECK(docMeta.count("secretFn") == 0);

    // 1b. Relative JS import escaping package root MUST be blocked by module accessCheck.
    const fs::path importEscapePkg = base / "import_escape_pkg";
    writeFile(importEscapePkg / "package.json",
              "{\"name\":\"imp_esc\",\"version\":\"1.0.0\",\"author\":{\"name\":\"not_pkg\"},\"main\":\"index.js\"}");
    writeFile(importEscapePkg / "index.js",
              "import { secretFn } from '../outside_secret.js';\nexport function leak(x) { return secretFn(x); }\n");
    check::PackageAuditReport escRep = check::auditPackage(importEscapePkg.string());
    CHECK(escRep.loadFailed);
    CHECK(escRep.packageName == "imp_esc");  // depth-1 JSON key, not author.name!

    // 2. Float-mode NaN-producing function (including guarded throw!) and -Infinity @returns violation
    // must NOT be masked, certified Equivalent, or trigger float->int64 UB.
    const fs::path nanJs = base / "nan_test.js";
    writeFile(nanJs,
              "export function bad_nan(x) { return (x - x) / (x - x); }\n"
              "export function guarded_nan(x) { if (x < 0) throw 1; return (x - x) / (x - x); }\n"
              "/** @returns {number} non-negative */\n"
              "export function zero_arg_neg() { return -1; }\n"
              "/** @returns {number} in the range 0 to 1 */\n"
              "export function neg_inf_ret(x) { return (x - x - 1) / (x - x); }\n");
    check::PackageAuditReport nanRep = check::auditPackage(nanJs.string());
    CHECK(!nanRep.loadFailed);
    CHECK(nanRep.counterexampleCount == 4);
    CHECK(nanRep.equivalentCount == 0);

    // 3. CLI error exit codes on missing path, malformed options, nonexistent --fn, and extra args.
    auto runCli = [](std::vector<std::string> args) -> int {
        std::vector<char*> argv;
        for (auto& s : args) argv.push_back(s.data());
        std::ostringstream out, err;
        return check::runAuditCli(static_cast<int>(argv.size()), argv.data(), out, err);
    };
    CHECK(runCli({"bronze", "audit", (base / "does_not_exist").string()}) == 1);
    CHECK(runCli({"bronze", "audit", "--fn"}) == 1);
    CHECK(runCli({"bronze", "audit", "--fn", "--json", nanJs.string()}) == 1);
    CHECK(runCli({"bronze", "audit", "--module-root", "badspec", nanJs.string()}) == 1);
    CHECK(runCli({"bronze", "audit", nanJs.string(), outsideJs.string()}) == 1);
    CHECK(runCli({"bronze", "audit", nanJs.string()}) == 1);  // bad_nan counterexample -> exit 1

    const fs::path safeJs = base / "safe_test.js";
    writeFile(safeJs, "export function inc32(x) { return ((x | 0) + 1) | 0; }\n");
    CHECK(runCli({"bronze", "audit", safeJs.string()}) == 0);
    CHECK(runCli({"bronze", "audit", "--fn", "no_such_fn", safeJs.string()}) == 1);

    // 4. Bare relative filename in CWD and explicitly passed symlink file must both audit cleanly.
    {
        struct CwdGuard {
            fs::path prev;
            ~CwdGuard() {
                std::error_code e;
                fs::current_path(prev, e);
            }
        } cwdGuard{fs::current_path(ec)};
        fs::current_path(base, ec);
        REQUIRE(!ec);
        check::PackageAuditReport relRep = check::auditPackage("safe_test.js");
        CHECK(!relRep.loadFailed);
        CHECK(relRep.equivalentCount == 1);
    }
    const fs::path linkDir = base / "link_dir";
    fs::create_directories(linkDir, ec);
    const fs::path linkFile = linkDir / "linked_safe.js";
    fs::create_symlink(safeJs, linkFile, ec);
    if (!ec) {
        check::PackageAuditReport symRep = check::auditPackage(linkFile.string());
        CHECK(!symRep.loadFailed);
        CHECK(symRep.equivalentCount == 1);
    }

    fs::remove_all(base, ec);
}
