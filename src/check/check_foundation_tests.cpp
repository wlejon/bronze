#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <cstdint>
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
#include "lex/lexer.h"
#include "lower/lower.h"
#include "opt/pipeline/pipeline.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

using namespace bronze;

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
