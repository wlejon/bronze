#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <brass/verify/bv_solver.hpp>
#include <doctest/doctest.h>

#include "check/aot_roundtrip.h"
#include "check/il_interp.h"
#include "check/il_to_js.h"
#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"
#include "check/solve_fn.h"
#include "lex/lexer.h"
#include "lower/lower.h"
#include "opt/pipeline/pipeline.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

using namespace bronze;

// Compared over floats, a counterexample's values are doubles' bits, and the
// report says so: x / 3 and x * (1 / 3) differ at a finite x and return
// finite, different doubles.
TEST_CASE("Float counterexample values are flagged as doubles") {
    auto rep = check::proveSourceEquivalent(
        "function f(x) { return x / 3; }",
        "function f(x) { return x * (1 / 3); }",
        "f");
    REQUIRE(rep.hasCounterexample());
    CHECK(rep.floatValues);
    REQUIRE(rep.counterexampleArgs.size() == 1);
    double x, a, b;
    std::memcpy(&x, &rep.counterexampleArgs[0], sizeof x);
    std::memcpy(&a, &rep.expectedOutput, sizeof a);
    std::memcpy(&b, &rep.actualOutput, sizeof b);
    CHECK(std::isfinite(x));
    CHECK(a == x / 3);
    CHECK(b == x * (1.0 / 3));
    CHECK(a != b);
    check::ProveEquivReport pr;
    pr.functions = rep.functions;
    CHECK(pr.renderText().find(std::to_string(rep.counterexampleArgs[0])) == std::string::npos);
}

TEST_CASE("EUF Congruence across Math Transcendentals in proveSourceEquivalent") {
    auto rep1 = check::proveSourceEquivalent(
        "function f(x, y) { return Math.sin(x + y) + Math.cos(x); }",
        "function f(x, y) { return Math.cos(x) + Math.sin(y + x); }",
        "f");
    CHECK(rep1.isEquivalent());

    auto rep2 = check::proveSourceEquivalent(
        "function g(a) { return Math.exp(a) + Math.exp(a); }",
        "function g(a) { return 2 * Math.exp(a); }",
        "g");
    CHECK(rep2.isEquivalent());

    // Soundness: distinct transcendentals must NOT prove equivalent
    auto rep3 = check::proveSourceEquivalent(
        "function h(x) { return Math.sin(x); }",
        "function h(x) { return Math.cos(x); }",
        "h");
    CHECK_FALSE(rep3.isEquivalent());
}

TEST_CASE("Symbolic Array Read-Over-Write Equivalence via Theory of Arrays") {
    const char* srcA = "function rw(a, i, j, v) { a[i] = v; return a[j]; }\n";
    const char* srcB = "function rw(a, i, j, v) { a[i] = v; return (i === j) ? v : a[j]; }\n";

    auto lowerSrc = [](const char* src, il::Module& mod) {
        SourceSet sources;
        const auto& buf = sources.add("sym.js", src);
        DiagnosticSink diags;
        auto toks = Lexer(buf, diags).lex();
        auto ast = Parser(std::move(toks), diags).parseModule("sym.js");
        REQUIRE(ast);
        auto inf = types::inferModule(*ast, diags);
        REQUIRE(inf);
        auto low = lower::lowerModule(*ast, diags, &*inf, nullptr, &sources);
        REQUIRE(low);
        mod = std::move(*low);
    };

    il::Module mA, mB;
    lowerSrc(srcA, mA);
    lowerSrc(srcB, mB);
    const il::Function* fnA = nullptr;
    const il::Function* fnB = nullptr;
    for (const auto& f : mA.functions) if (f.name == "rw") fnA = &f;
    for (const auto& f : mB.functions) if (f.name == "rw") fnB = &f;
    REQUIRE(fnA != nullptr);
    REQUIRE(fnB != nullptr);

    brass::verify::BVContext ctx;
    check::SymbolicHeapTable table(ctx);
    table.seedSymbolicArray("arg_0", 64, 64);
    std::vector<brass::verify::BVNodeId> args = {
        table.getObjectToken("arg_0"),
        ctx.make_sext(ctx.make_var("i", 32), 32),
        ctx.make_sext(ctx.make_var("j", 32), 32),
        ctx.make_sext(ctx.make_var("v", 32), 32),
    };
    brass::verify::BVNodeId rA = 0, rB = 0;
    std::string why;
    REQUIRE(check::evalIlFunctionSymbolic(ctx, mA, *fnA, args, true, &rA, &why, &table));
    REQUIRE(check::evalIlFunctionSymbolic(ctx, mB, *fnB, args, true, &rB, &why, &table));

    auto res = brass::verify::solve_nonzero(ctx, ctx.make_binary(brass::verify::BVOp::Ne, rA, rB, 1));
    CHECK(res.status == brass::verify::SolveOutcome::Unsat);
}

TEST_CASE("AOT-Round-Trip + E-Graph Optimization & Abductive Guard Synthesis") {
    // 1. Algebraic redundancy crushed via AOT + E-Graph and proven equivalent
    auto r1 = check::aotRoundtripOptimize(
        "function poly(a, b) { return (a * b) + (a * 7) - (b ^ b) + (b ^ b); }");
    CHECK(r1.verified);
    CHECK(r1.optimized);
    CHECK_FALSE(r1.guarded);
    CHECK(r1.opsAfter < r1.opsBefore);

    // 2. Dead control flow & inlining / redundancy via AOT IL -> JS roundtrip
    auto r2 = check::aotRoundtripOptimize(
        "function deadBranch(x) { let a = x * 8; let y = 2 + 3; return a + y - 5; }");
    CHECK(r2.verified);
    CHECK(r2.optimized);
    CHECK(r2.opsAfter < r2.opsBefore);

    // 3. Abductive guard synthesis: simplifies branchy abs(x) -> x under x >= 0
    check::AotRoundtripOptions go;
    go.enableCegis = false;
    go.enableEGraph = false;
    go.enableAotIlPass = false;
    go.enableGuardAbduction = true;
    auto r3 = check::aotRoundtripOptimize(
        "function fastAbs(x) { if (x < 0) return -x; return x; }", go);
    CHECK(r3.verified);
    CHECK(r3.optimized);
    CHECK(r3.guarded);
    CHECK(r3.guardExpression.find(">= 0") != std::string::npos);
    auto eq = check::proveSourceEquivalent(
        "function fastAbs(x) { if (x < 0) return -x; return x; }",
        r3.optimizedSource, "fastAbs");
    CHECK(eq.isEquivalent());
}

TEST_CASE("Solver Improvements: Sound Loop Unroll, u32, ArrayLiteral, Diamond, Strings, Objects, Callbacks, Preamble") {
    // 1. Symbolic loop bound exceeding unroll cap must return Unknown, NOT false SAT
    {
        check::SolveOptions opts;
        opts.domainMin = 0;
        opts.domainMax = 100;
        auto res = check::solveJsFunction(
            "(n, x) => { if (n < 0 || n > 100) return false; let s = 0; for (let i = 0; i < n; i++) s += x; return s !== n * x; }",
            opts);
        CHECK(res.status == check::SolveStatus::Unknown);
    }

    // 2. Bounded loop within unroll cap proves sound UNSAT
    {
        check::SolveOptions opts;
        opts.domainMin = 0;
        opts.domainMax = 8;
        auto res = check::solveJsFunction(
            "(n, x) => { if (n < 0 || n > 8) return false; let s = 0; for (let i = 0; i < n; i++) s += x; return s !== n * x; }",
            opts);
        CHECK(res.status == check::SolveStatus::Unsat);
    }

    // 3. { bitWidth: 32, unsigned: true } handles >>> 0 cleanly
    {
        check::SolveOptions opts;
        opts.bitWidth = 32;
        opts.isUnsigned = true;
        auto res = check::solveJsFunction(
            "(v) => { const r = ((v & 0xff) | (((v >>> 8) & 0xff) << 8) | (((v >>> 16) & 0xff) << 16) | (((v >>> 24) & 0xff) << 24)) >>> 0; return r !== v; }",
            opts);
        CHECK(res.status == check::SolveStatus::Unsat);
    }

    // 4. Local ArrayLiteral + symbolic ElemSet
    {
        check::SolveOptions opts;
        opts.domainMin = 0;
        opts.domainMax = 255;
        auto res = check::solveJsFunction(
            "(i, v) => { const a = [0, 0, 0, 0]; a[i & 3] = v; return a[i & 3] !== v; }",
            opts);
        CHECK(res.status == check::SolveStatus::Unsat);
    }

    // 5. Pure local diamond merge avoids path explosion on chained conditionals
    {
        check::SolveOptions opts;
        opts.domainMin = 0;
        opts.domainMax = 255;
        auto res = check::solveJsFunction(
            "(b0, b1, b2, b3) => {\n"
            "  const s3 = (b3 & 0xE0) === 0xC0 || (b3 & 0xF0) === 0xE0 || (b3 & 0xF8) === 0xF0;\n"
            "  const c3 = (b3 & 0xC0) === 0x80;\n"
            "  const s2 = (b2 & 0xF0) === 0xE0 || (b2 & 0xF8) === 0xF0;\n"
            "  const c2 = (b2 & 0xC0) === 0x80;\n"
            "  const s1 = (b1 & 0xF8) === 0xF0;\n"
            "  const cut = s3 ? 1 : (c3 ? (s2 ? 2 : (c2 && s1 ? 3 : 0)) : 0);\n"
            "  const ok1 = (b3 & 0x80) === 0;\n"
            "  const ok2 = (b2 & 0xE0) === 0xC0 && c3;\n"
            "  const ok3 = (b1 & 0xF0) === 0xE0 && c2 && c3;\n"
            "  const ok4 = (b0 & 0xF8) === 0xF0 && (b1 & 0xC0) === 0x80 && c2 && c3;\n"
            "  return (ok1 || ok2 || ok3 || ok4) && cut !== 0;\n"
            "}",
            opts);
        CHECK(res.status == check::SolveStatus::Unsat);
    }

    // 6. Bounded string parameter
    {
        check::SolveOptions opts;
        opts.stringParamLengths["s"] = 4;
        auto satRes = check::solveJsFunction(
            "(s) => s.length >= 2 && s.charCodeAt(0) === 65 && s.charCodeAt(1) === 66",
            opts);
        CHECK(satRes.status == check::SolveStatus::Sat);
        CHECK(satRes.stringModels["s"].size() >= 2);
        CHECK(satRes.stringModels["s"].substr(0, 2) == "AB");
    }

    // 7. Object parameter fields + preamble helper/constants + symbolic callback UF
    {
        check::SolveOptions opts;
        opts.objectParamFields["r"] = {"x", "width"};
        opts.domainMin = -100;
        opts.domainMax = 100;
        auto objRes = check::solveJsFunction(
            "(r) => { const l = Math.min(r.x, r.x + r.width); const rt = Math.max(r.x, r.x + r.width); return l > rt; }",
            opts);
        CHECK(objRes.status == check::SolveStatus::Unsat);

        check::SolveOptions cbOpts;
        cbOpts.arrayParamLengths["a"] = 4;
        cbOpts.callbackParams.insert("fn");
        cbOpts.preambleSource = "const table = [10, 20, 30, 40];\nfunction $ToObject(v) { return v; }\nfunction $Call(f, t, x, k) { return f(x, k); }\n";
        cbOpts.domainMin = -20;
        cbOpts.domainMax = 20;
        auto cbRes = check::solveJsFunction(
            "(a, fn, idx) => {\n"
            "  const o = $ToObject(a);\n"
            "  const i = idx & 3;\n"
            "  if (table[i] < 10 || table[i] > 40) return true;\n"
            "  let all = true; for (let k = 0; k < 4; k++) if (!$Call(fn, undefined, o[k], k)) { all = false; break; }\n"
            "  let someF = false; for (let k = 0; k < 4; k++) if (!$Call(fn, undefined, o[k], k)) { someF = true; break; }\n"
            "  return all === someF;\n"
            "}",
            cbOpts);
        CHECK(cbRes.status == check::SolveStatus::Unsat);
    }

    // 8. Negated || diamond guard tightens divisor domain before modulo
    {
        check::SolveOptions opts;
        opts.domainMin = -1000;
        opts.domainMax = 1000;
        auto modRes = check::solveJsFunction(
            "(g, layer) => {\n"
            "  if (g < 2 || g > 64) return false;\n"
            "  if (layer < 0 || layer >= g * g) return false;\n"
            "  return (layer % g) < 0;\n"
            "}",
            opts);
        INFO("error=" << modRes.error);
        CHECK(modRes.status == check::SolveStatus::Unsat);
    }
}
