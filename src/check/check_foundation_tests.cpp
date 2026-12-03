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
#include "check/prove_fn.h"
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

// An encode that throws on every x leaves the round trip unrun, not proven
// (bro.net.sync's spawn throws off a host, and despawn returns undefined).
TEST_CASE("Round trip with an encode that always throws is not proven") {
    auto vac = check::proveRoundTripSource(
        "function enc(x) { throw new Error('host-only'); }\n"
        "function dec(y) { return undefined; }",
        "enc", "dec", INT32_MIN, INT32_MAX, nullptr);
    CHECK_FALSE(vac.isEquivalent());
    CHECK(vac.detail.find("never run") != std::string::npos);

    auto ok = check::proveRoundTripSource(
        "function enc(x) { if (x < 0) throw new Error('neg'); return x ^ 5; }\n"
        "function dec(y) { return y ^ 5; }",
        "enc", "dec", INT32_MIN, INT32_MAX, nullptr);
    CHECK(ok.isEquivalent());
}

namespace {
const check::FunctionEquivResult* equivOf(const check::ProveEquivReport& rep, const std::string& name) {
    for (const auto& f : rep.functions) {
        if (f.name == name) return &f;
    }
    return nullptr;
}
}  // namespace

TEST_CASE("this: fields of the receiver are inputs and post-state") {
    auto rep = check::proveSourceEquiv(
        "function half() { return this.n / 2; }\n"
        "function dbl() { return this.n * 2; }\n"
        "function addTo(v) { this.x = this.x + v.x; this.y = this.y + v.y; return this; }",
        "function half() { return this.n * 0.5; }\n"
        "function dbl() { return this.n * 3; }\n"
        "function addTo(v) { this.y = this.y + v.y; this.x = this.x + v.x; return this; }");
    const auto* half = equivOf(rep, "half");
    const auto* dbl = equivOf(rep, "dbl");
    const auto* addTo = equivOf(rep, "addTo");
    REQUIRE(half);
    REQUIRE(dbl);
    REQUIRE(addTo);
    CHECK(half->status == check::EquivStatus::Equivalent);
    CHECK(dbl->status == check::EquivStatus::Counterexample);
    CHECK(addTo->status == check::EquivStatus::Equivalent);
}

TEST_CASE("this: every aliasing of the receiver and object parameters is checked") {
    auto rep = check::proveSourceEquiv(
        "function setGet(v) { this.x = 1; v.x = 2; return this.x; }\n"
        "function twoArgs(a, b) { a.x = 1; b.x = 2; return a.x; }\n"
        "function order(a, b) { a.x = 1; b.x = 2; }\n"
        "function readOnly(a, b) { return a.x + b.x; }",
        "function setGet(v) { this.x = 1; v.x = 2; return 1; }\n"
        "function twoArgs(a, b) { a.x = 1; b.x = 2; return 1; }\n"
        "function order(a, b) { b.x = 2; a.x = 1; }\n"
        "function readOnly(a, b) { return b.x + a.x; }");
    const auto* setGet = equivOf(rep, "setGet");
    const auto* twoArgs = equivOf(rep, "twoArgs");
    const auto* order = equivOf(rep, "order");
    const auto* readOnly = equivOf(rep, "readOnly");
    REQUIRE(setGet);
    REQUIRE(twoArgs);
    REQUIRE(order);
    REQUIRE(readOnly);
    // Each differs only when two of its objects are one.
    CHECK(setGet->status == check::EquivStatus::Counterexample);
    REQUIRE(setGet->sameObjectAs.size() == 1);
    CHECK(setGet->sameObjectAs[0] == "this");
    CHECK(twoArgs->status == check::EquivStatus::Counterexample);
    REQUIRE(twoArgs->sameObjectAs.size() == 2);
    CHECK(twoArgs->sameObjectAs[1] == "a");
    CHECK(order->status == check::EquivStatus::Counterexample);
    CHECK(readOnly->status == check::EquivStatus::Equivalent);
    CHECK(rep.renderText().find("v = this") != std::string::npos);
}

TEST_CASE("this: identity, fields that are objects, and the least aliasing are checked") {
    auto rep = check::proveSourceEquiv(
        "function ident(v) { return v === this ? 1 : 0; }\n"
        "function nested(v) { this.p.x = 1; v.x = 2; return this.p.x; }\n"
        "function pq() { this.p.x = 1; this.q.x = 2; return this.p.x; }\n"
        "function cyc() { this.p.x = 1; this.x = 2; return this.p.x; }\n"
        "function bc(a, b, c) { a.y = 5; b.x = 1; c.x = 2; return b.x; }\n"
        "function ro3(a, b, c) { return a.x + b.x + c.x; }\n"
        "function pqOk() { this.p.x = 1; this.q.y = 2; return this.p.x; }\n"
        "function mx2(a, b) { return Math.max(a, b) + Math.min(a, b); }\n"
        "function elem(a, i, j) { a[i].x = 1; a[j].x = 2; return a[i].x; }",
        "function ident(v) { return 0; }\n"
        "function nested(v) { this.p.x = 1; v.x = 2; return 1; }\n"
        "function pq() { this.p.x = 1; this.q.x = 2; return 1; }\n"
        "function cyc() { this.p.x = 1; this.x = 2; return 1; }\n"
        "function bc(a, b, c) { a.y = 5; b.x = 1; c.x = 2; return 1; }\n"
        "function ro3(a, b, c) { return c.x + b.x + a.x; }\n"
        "function pqOk() { this.p.x = 1; this.q.y = 2; return 1; }\n"
        "function mx2(a, b) { return a + b; }\n"
        "function elem(a, i, j) { a[i].x = 1; a[j].x = 2; return 1; }");
    auto get = [&](const char* n) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        return f;
    };
    auto groups = [](const check::FunctionEquivResult* f) {
        std::string s;
        for (const auto& g : f->sameObjects) {
            s += "[";
            for (const auto& m : g) s += m + ",";
            s += "]";
        }
        return s;
    };
    // v === this is a question of identity: v is this in one aliasing.
    CHECK(get("ident")->status == check::EquivStatus::Counterexample);
    CHECK(groups(get("ident")) == "[this,v,]");
    // v may be the object in this.p.
    CHECK(get("nested")->status == check::EquivStatus::Counterexample);
    CHECK(groups(get("nested")) == "[v,this.p,]");
    REQUIRE(get("nested")->sameObjectAs.size() == 1);
    CHECK(get("nested")->sameObjectAs[0] == "this.p");
    CHECK(groups(get("pq")) == "[this.p,this.q,]");
    CHECK(groups(get("cyc")) == "[this,this.p,]");
    // The least aliasing that differs: b and c, not all three.
    CHECK(groups(get("bc")) == "[b,c,]");
    CHECK(get("ro3")->status == check::EquivStatus::Equivalent);
    CHECK(get("pqOk")->status == check::EquivStatus::Equivalent);
    // Numbers passed to a builtin are not objects.
    CHECK(get("mx2")->status == check::EquivStatus::Equivalent);
    // a[i] and a[j] may be one object: not decided.
    CHECK(get("elem")->status == check::EquivStatus::Unknown);
    CHECK(rep.renderText().find("nested: COUNTEREXAMPLE (v = this.p) with v and this.p the same object") !=
          std::string::npos);
}

TEST_CASE("this: objects that are one share their fields from the start, builtins' writes included") {
    auto rep = check::proveSourceEquiv(
        "function push(a, b) { a.push(1); return b.length; }\n"
        "function eqWrite(a, b) { b.x = 2; a.x = 1; return a === b ? b.x : 1; }\n"
        "function eqWriteDiff(a, b) { b.x = 2; a.x = 1; return a === b ? b.x : 0; }\n"
        "function pqEq() { this.q.x = 2; this.p.x = 1; return this.p === this.q ? this.q.x : 1; }\n"
        "function stored(a, b) { a.p = b; b.x = 2; return a.p.x; }",
        "function push(a, b) { const n = b.length; a.push(1); return n; }\n"
        "function eqWrite(a, b) { b.x = 2; a.x = 1; return 1; }\n"
        "function eqWriteDiff(a, b) { b.x = 2; a.x = 1; return 0; }\n"
        "function pqEq() { this.q.x = 2; this.p.x = 1; return 1; }\n"
        "function stored(a, b) { a.p = b; b.x = 2; return 2; }");
    auto get = [&](const char* n) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        return f;
    };
    // a.push writes a's length, which b.length reads when a is b.
    CHECK(get("push")->status == check::EquivStatus::Counterexample);
    // a === b with both writes made to one object: b.x is 1, as the new one returns.
    CHECK_MESSAGE(get("eqWrite")->status == check::EquivStatus::Equivalent, get("eqWrite")->detail);
    CHECK(get("eqWriteDiff")->status == check::EquivStatus::Counterexample);
    CHECK_MESSAGE(get("pqEq")->status == check::EquivStatus::Equivalent, get("pqEq")->detail);
    CHECK_MESSAGE(get("stored")->status == check::EquivStatus::Equivalent, get("stored")->detail);
}

TEST_CASE("this: a class's methods call its own methods, not a builtin of the same name") {
    const char* oldSrc =
        "class V {\n"
        "  constructor(x, y) { this.x = x; this.y = y; }\n"
        "  set(x, y) { this.x = x; this.y = y; return this; }\n"
        "  neg() { return this.set(-this.x, -this.y); }\n"
        "  get sum() { return this.x + this.y; }\n"
        "  sumTwice() { return this.sum * 2; }\n"
        "  swapFrom(v) { this.x = v.y; this.y = v.x; return this; }\n"
        "}\n";
    auto same = check::proveSourceEquiv(oldSrc,
        "class V {\n"
        "  constructor(x, y) { this.x = x; this.y = y; }\n"
        "  set(x, y) { this.y = y; this.x = x; return this; }\n"
        "  neg() { this.x = -this.x; this.y = -this.y; return this; }\n"
        "  get sum() { return this.y + this.x; }\n"
        "  sumTwice() { return this.sum + this.sum; }\n"
        "  swapFrom(v) { this.x = v.y; this.y = v.x; return this; }\n"
        "}\n");
    for (const char* n : {"V.set", "V.neg", "V.sumTwice", "V.swapFrom"}) {
        const auto* f = equivOf(same, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }

    auto diff = check::proveSourceEquiv(oldSrc,
        "class V {\n"
        "  constructor(x, y) { this.x = x; this.y = y; }\n"
        "  set(x, y) { this.x = x; this.y = y; return this; }\n"
        "  neg() { this.x = -this.x; return this; }\n"
        "  get sum() { return this.x + this.y; }\n"
        "  sumTwice() { return this.sum * 2; }\n"
        "  swapFrom(v) { const a = v.x, b = v.y; this.x = b; this.y = a; return this; }\n"
        "}\n");
    const auto* neg = equivOf(diff, "V.neg");
    const auto* swapFrom = equivOf(diff, "V.swapFrom");
    REQUIRE(neg);
    REQUIRE(swapFrom);
    // neg leaves this.y: a post-state field only the old one writes.
    CHECK(neg->status == check::EquivStatus::Counterexample);
    // swapFrom differs only when v is this.
    CHECK(swapFrom->status == check::EquivStatus::Counterexample);
    REQUIRE(swapFrom->sameObjectAs.size() == 1);
    CHECK(swapFrom->sameObjectAs[0] == "this");
}

TEST_CASE("calls outside the module: the same calls on the same state are the same, nothing else is") {
    auto rep = check::proveSourceEquiv(
        "function nOrder(o) { o.a(); o.b(); return 1; }\n"
        "function nArgs(o, x, y) { o.f(x, y); return 1; }\n"
        "function nMoved(o) { o.x = 1; o.h(); return 0; }\n"
        "function nLocal(o) { o.h({ x: 1 }); return 0; }\n"
        "function nArray(o) { o.h([1, 2]); return 0; }\n"
        "function nString(o) { o.h('ab'); return 0; }\n"
        "function nPlus(o) { return o.g() + 1; }\n"
        "function nUnary(o) { return o.g(); }\n"
        "function nCmp(o) { return o.g() === 0 ? 1 : 2; }\n"
        "function nMath(o) { return Math.max(o.g(), 1); }\n"
        "function nReadAfter(o) { const a = o.x; o.h(); return o.x - a; }\n"
        "function nEscaped(o) { const v = { x: 1 }; o.h(v); return v.x; }\n"
        "function nFieldObj(o) { const p = o.p; o.h(); return p === o.p ? 1 : 2; }\n"
        "function nDropped(o) { o.h(); return 1; }\n"
        "function nTwice(o) { o.h(); o.h(); return 0; }\n"
        "function pRet(o) { const r = o.h(1); return r; }\n"
        "function pSum(o) { o.a(); const v = o.x; return v + v; }\n"
        "function pBranch(o) { if (o.isOn()) return 1; return 2; }\n"
        "function pString(o) { const s = 'ab'; const t = {}; t.k = 1; o.h(s); return t.k; }\n"
        "function pCount(o) { o.count += 1; o.el.update(o.count); return 0; }\n"
        "function pLocalKept(o) { const v = { x: 1 }; o.h(); return v.x; }\n"
        "function pStore(o) { o.v = o.g(); return o.v; }\n",
        "function nOrder(o) { o.b(); o.a(); return 1; }\n"
        "function nArgs(o, x, y) { o.f(y, x); return 1; }\n"
        "function nMoved(o) { o.h(); o.x = 1; return 0; }\n"
        "function nLocal(o) { o.h({ x: 2 }); return 0; }\n"
        "function nArray(o) { o.h([1, 3]); return 0; }\n"
        "function nString(o) { o.h('ac'); return 0; }\n"
        "function nPlus(o) { return 1 + o.g(); }\n"
        "function nUnary(o) { return +o.g(); }\n"
        "function nCmp(o) { return !o.g() ? 1 : 2; }\n"
        "function nMath(o) { const v = o.g(); return v > 1 ? v : 1; }\n"
        "function nReadAfter(o) { o.h(); return 0; }\n"
        "function nEscaped(o) { const v = { x: 1 }; o.h(v); return 1; }\n"
        "function nFieldObj(o) { o.h(); return 1; }\n"
        "function nDropped(o) { return 1; }\n"
        "function nTwice(o) { o.h(); return 0; }\n"
        "function pRet(o) { return o.h(1); }\n"
        "function pSum(o) { o.a(); return 2 * o.x; }\n"
        "function pBranch(o) { return o.isOn() ? 1 : 2; }\n"
        "function pString(o) { o.h('ab'); return 1; }\n"
        "function pCount(o) { const c = o.count + 1; o.count = c; o.el.update(c); return 0; }\n"
        "function pLocalKept(o) { o.h(); return 1; }\n"
        "function pStore(o) { return (o.v = o.g()); }\n");
    for (const auto& f : rep.functions) {
        if (f.name[0] == 'p') {
            CHECK_MESSAGE(f.status == check::EquivStatus::Equivalent, f.name, ": ", f.detail);
            CHECK_MESSAGE(f.detail.find("calls outside the module") != std::string::npos, f.name, ": ", f.detail);
        } else if (f.name == "nOrder" || f.name == "nDropped" || f.name == "nTwice") {
            // Different calls outside, whatever they return: told apart.
            CHECK_MESSAGE(f.status == check::EquivStatus::Counterexample, f.name, ": ", f.detail);
            CHECK_MESSAGE(!f.callsDiffer.empty(), f.name, ": ", f.detail);
        } else {
            CHECK_MESSAGE(f.status == check::EquivStatus::Unknown, f.name, ": ", f.detail);
        }
    }
    CHECK(rep.functions.size() == 22);

    // A method of the module, changed, is not taken for a call outside it.
    auto sib = check::proveSourceEquiv(
        "class C { other() { return 1; } }\nfunction f(o) { return o.other(); }\n",
        "class C { other() { return 2; } }\nfunction f(o) { return o.other(); }\n");
    const auto* f = equivOf(sib, "f");
    REQUIRE(f);
    CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, f->detail);
}

TEST_CASE("a string from a ternary or a long concatenation is concatenated, never added") {
    const std::string longLit(72, 'c');
    auto rep = check::proveSourceEquiv(
        "export const X = (p, r) => `f(${p})` + '" + longLit + "' + (r ? 'b' : '');\n"
        "export const T = (q, r) => (q ? 'a' : '') + (r ? 'b' : '');\n"
        "export const D = (q, r) => (q ? 'a' : '') + (r ? 'b' : '');\n"
        "export const Y = (p, r) => `f(${p}) {\\n` + 'aaaaaaaaaaaa\\n' + 'bbbbbbbbbbbb\\n' +\n"
        "    (r ? 'dddddddddddd\\n' + 'eeeeeeeeeeee\\n' + 'ff\\n' : '') + 'gggggggggggg\\n' + '}\\n';\n",
        "export const X = (p, r) => `f(${p})` + '" + longLit + "' + (r ? 'b' : '');\n"
        "export const T = (q, r) => (q ? 'a' : '') + (r ? 'b' : '');\n"
        "export const D = (q, r) => (q ? 'a' : '') + (r ? 'bb' : '');\n"
        "export const Y = (p, r) => `f(${p}) {\\n` + 'aaaaaaaaaaaa\\n' + 'bbbbbbbbbbbb\\n' + 'cc\\n' +\n"
        "    (r ? 'dddddddddddd\\n' + 'eeeeeeeeeeee\\n' + 'ff\\n' : '') + 'gggggggggggg\\n' + '}\\n';\n");
    for (const char* n : {"X", "T"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE((f->status == check::EquivStatus::Equivalent || f->status == check::EquivStatus::Bounded), n,
                      ": ", f->detail);
        CHECK(f->detail.find("2^53") == std::string::npos);
    }
    const auto* d = equivOf(rep, "D");
    REQUIRE(d);
    CHECK(d->status == check::EquivStatus::Counterexample);
    // A line added to a long template: a difference of strings, not of the
    // doubles their encodings would be as numbers.
    const auto* y = equivOf(rep, "Y");
    REQUIRE(y);
    CHECK_MESSAGE(y->status == check::EquivStatus::Counterexample, y->detail);
    CHECK(!y->floatValues);
}

TEST_CASE("prove-equiv pairs same-named functions by place and order, never by name alone") {
    const char* oldSrc =
        "export const fs = [function (x) { return x + 1; }, function (x) { return x * 2; }];\n";
    // The second callback is rewritten; each is paired with its own.
    auto rep = check::proveSourceEquiv(
        oldSrc, "export const fs = [function (x) { return x + 1; }, function (x) { return x + x; }];\n");
    REQUIRE(rep.functions.size() == 2);
    for (const auto& f : rep.functions) CHECK_MESSAGE(f.status == check::EquivStatus::Equivalent, f.detail);

    // One inserted between: the unchanged first is paired, the rest are not
    // guessed at.
    il::Module oldMod, newMod;
    REQUIRE(check::lowerSingleSourceForEquiv(oldSrc, "old.js", oldMod));
    REQUIRE(check::lowerSingleSourceForEquiv(
        "export const fs = [function (x) { return x + 1; }, function (y) { return 0; },"
        " function (x) { return x + x; }];\n",
        "new.js", newMod));
    auto ins = check::proveModuleEquiv(oldMod, newMod, "", true);
    CHECK(ins.functions.empty());
    CHECK(ins.unchanged.size() == 1);
    CHECK(ins.unpaired.size() == 1);
    CHECK(!ins.allEquivalent());

    // A callback inserted before one with a function inside it: the inner
    // function is not paired with the inserted callback's.
    il::Module nestOld, nestNew;
    REQUIRE(check::lowerSingleSourceForEquiv(
        "export const fs = [function (x) { const g = (y) => y + 1; return g(x) * 2; }];\n", "old.js", nestOld));
    REQUIRE(check::lowerSingleSourceForEquiv(
        "export const fs = [function (x) { const g = (y) => y - 1; return g(x) + 5; },\n"
        "                   function (x) { const g = (y) => y + 1; return g(x) * 3; }];\n",
        "new.js", nestNew));
    auto nest = check::proveModuleEquiv(nestOld, nestNew, "", true);
    for (const auto& f : nest.functions) {
        CHECK_MESSAGE(f.status != check::EquivStatus::Counterexample, f.name, " compared with another: ", f.detail);
    }
    CHECK(!nest.unpaired.empty());
}

TEST_CASE("an object a constructor outside the module makes is its arguments' call") {
    auto rep = check::proveSourceEquiv(
        "export function a(t) { return new host.Spec(t); }\n"
        "export function b(t) { return new host.Spec(t); }\n"
        "export function c(t) { if (t < 0) throw new Error('neg'); return t; }\n",
        "export function a(n) { return new host.Spec(n || ''); }\n"
        "export function b(n) { const k = n; return new host.Spec(k); }\n"
        "export function c(t) { if (t < 0) throw new Error('negative'); return t; }\n");
    const auto* a = equivOf(rep, "a");
    REQUIRE(a);
    CHECK_MESSAGE(a->status != check::EquivStatus::Equivalent, a->detail);
    CHECK(a->status != check::EquivStatus::Bounded);
    const auto* b = equivOf(rep, "b");
    REQUIRE(b);
    CHECK_MESSAGE(b->status == check::EquivStatus::Equivalent, b->detail);
    // What is thrown is not compared, only that it is.
    const auto* c = equivOf(rep, "c");
    REQUIRE(c);
    CHECK_MESSAGE((c->status == check::EquivStatus::Equivalent || c->status == check::EquivStatus::Bounded),
                  c->detail);
}

TEST_CASE("a call result compared, tested for nullish or read, and instanceof on what is not the module's") {
    auto rep = check::proveSourceEquiv(
        "export function eqU(v) { const r = host.get(v); return r === undefined ? 1 : 2; }\n"
        "export function nul(v) { const r = host.get(v); return r == null ? 0 : 1; }\n"
        "export function sym(v) { const r = host.get(v); return r === 5 ? 1 : 2; }\n"
        "export function loose(v) { const r = host.get(v); return r == 0 ? 1 : 2; }\n"
        "export function fld(v) { return host.get(v).x; }\n"
        "export function fldKey(v) { return host.get(v).x; }\n"
        "export function fldWhen(v) { const r = host.get(v); host.poke(); return r.x; }\n"
        "export function inst(v) { return v instanceof Float32Array ? 1 : 2; }\n"
        "export function instC(v) { return v instanceof Float32Array ? 1 : 2; }\n",
        "export function eqU(v) { const r = host.get(v); return r === undefined ? 1 : 2; }\n"
        "export function nul(v) { const r = host.get(v); return r != null ? 1 : 0; }\n"
        "export function sym(v) { const r = host.get(v); return 5 === r ? 1 : 2; }\n"
        "export function loose(v) { const r = host.get(v); return r === 0 ? 1 : 2; }\n"
        "export function fld(v) { const r = host.get(v); return r.x; }\n"
        "export function fldKey(v) { return host.get(v).y; }\n"
        "export function fldWhen(v) { const r = host.get(v); const x = r.x; host.poke(); return x; }\n"
        "export function inst(v) { return v instanceof Float32Array ? 1 : 2; }\n"
        "export function instC(v) { return v instanceof Float64Array ? 1 : 2; }\n");
    for (const char* n : {"eqU", "nul", "sym", "fld", "inst"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    // `==` is not `===`; another field; a field read before a call against
    // one read after it; another class.
    for (const char* n : {"loose", "fldKey", "fldWhen", "instC"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("typeof, null, booleans under === and Array.isArray answer as JS does") {
    auto rep = check::proveSourceEquiv(
        "export function tb(a, b) { return typeof (a < b) === 'boolean' ? 1 : 2; }\n"
        "export function to(a) { const o = {x: a}; return typeof o === 'object' ? 1 : 2; }\n"
        "export function nu(a) { return null === undefined ? 1 : 2; }\n"
        "export function lnu(a) { return null == undefined ? 1 : 2; }\n"
        "export function bt(a) { return true === 1 ? 1 : 2; }\n"
        "export function phi(a) { const v = a ? null : undefined; return v === null ? 1 : 2; }\n"
        "export function tn(a) { return typeof null; }\n"
        "export function ia(a) { const o = [a]; return Array.isArray(o) ? 1 : 2; }\n"
        "export function ib(a, b) { return (a < b) === true ? 1 : 2; }\n"
        "export function rn(a) { return a ? null : undefined; }\n",
        "export function tb(a, b) { return 1; }\n"
        "export function to(a) { return 1; }\n"
        "export function nu(a) { return 1; }\n"
        "export function lnu(a) { return 1; }\n"
        "export function bt(a) { return 1; }\n"
        "export function phi(a) { return 1; }\n"
        "export function tn(a) { return 'undefined'; }\n"
        "export function ia(a) { return 1; }\n"
        "export function ib(a, b) { return a < b ? 1 : 2; }\n"
        "export function rn(a) { return undefined; }\n");
    for (const char* n : {"tb", "to", "lnu", "ia", "ib"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    // null is not undefined under ===, nor returned; true is not 1; typeof
    // null is 'object'.
    for (const char* n : {"nu", "bt", "phi", "tn", "rn"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
    }
    // A parameter is a number or an object: `typeof a` in a switch, kept in
    // a variable, or tested, the same whichever way it is asked; and not
    // known to be either.
    auto given = check::proveSourceEquiv(
        "export function s1(a) { switch (typeof a) { case 'number': return 1; case 'object': return 2; default: return 3; } }\n"
        "export function s2(a) { const t = typeof a; return t === 'object' ? 1 : 0; }\n"
        "export function s3(a) { return typeof a === 'object' ? 1 : 0; }\n"
        "export function s4(a) { const t = typeof a; return t === 'object' ? 1 : 0; }\n"
        "export function s5(a) { return typeof a; }\n"
        "export function s6(a) { return typeof a === 'number' ? 1 : 0; }\n",
        "export function s1(a) { return typeof a === 'number' ? 1 : (typeof a === 'object' ? 2 : 3); }\n"
        "export function s2(a) { return typeof a === 'object' ? 1 : 0; }\n"
        "export function s3(a) { return typeof a !== 'number' ? 1 : 0; }\n"
        "export function s4(a) { return typeof a === 'number' ? 1 : 0; }\n"
        "export function s5(a) { return 'number'; }\n"
        "export function s6(a) { return typeof a === 'object' ? 0 : 1; }\n");
    for (const char* n : {"s1", "s2"}) {
        const auto* f = equivOf(given, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    // The same for a number or an object, not for undefined, which a
    // parameter tested with typeof may be.
    for (const char* n : {"s3", "s6"}) {
        const auto* f = equivOf(given, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
        REQUIRE(f->argKinds.size() == 1);
        CHECK(f->argKinds[0] == 2);
    }
    for (const char* n : {"s4", "s5"}) {
        const auto* f = equivOf(given, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a boolean or null kept in a field, an element or a loop variable stays one") {
    auto rep = check::proveSourceEquiv(
        "export function k1(a) { const o = {x: a > 0}; return o.x === true ? 1 : 2; }\n"
        "export function k2(a) { const o = {x: null}; return o.x === null ? 1 : 2; }\n"
        "export function k3(a) { const o = {x: 1}; if (a > 0) o.x = true; return o.x === 1 ? 1 : 2; }\n"
        "export function k4(a) { const r = [a > 0, 2]; return r[0] === true ? 1 : 2; }\n"
        "export function k5(a) { const r = [false, 2]; r[a & 1] = 5; return r[0] === false ? 1 : 2; }\n"
        "export function k6(o) { o.x = true; return 0; }\n"
        "export function k7(n) { let f = false; for (let i = 0; i < n; i++) { f = i > 3; } return f; }\n"
        "export function p1(a) { const o = {x: a > 0}; return o.x === true ? 1 : 2; }\n"
        "export function p2(n) { let s = 0; for (let i = 0; i < n; i++) { s = s + i; } return s === 6 ? 1 : 2; }\n",
        "export function k1(a) { return 2; }\n"
        "export function k2(a) { return 2; }\n"
        "export function k3(a) { return 1; }\n"
        "export function k4(a) { return 2; }\n"
        "export function k5(a) { return 2; }\n"
        "export function k6(o) { o.x = 1; return 0; }\n"
        "export function k7(n) { let f = 0; for (let i = 0; i < n; i++) { f = i > 3 ? 1 : 0; } return f; }\n"
        "export function p1(a) { return a > 0 ? 1 : 2; }\n"
        "export function p2(n) { let s = 0; for (let i = 0; i < n; i++) { s += i; } return s === 6 ? 1 : 2; }\n");
    for (const char* n : {"k1", "k2", "k3", "k4", "k5", "k6", "k7"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
    }
    for (const char* n : {"p1", "p2"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("a variable a closure or the module keeps: what a callee writes, its kind, what is left") {
    auto rep = check::proveSourceEquiv(
        "let count = 0;\n"
        "let flag = true;\n"
        "export function inc(a) { count = count + a; return 0; }\n"
        "export function cw(a) { let f = 0; const g = () => { f = a; }; g(); return f; }\n"
        "export function c1(a) { let f = a > 0; const g = () => f; return g() === true ? 1 : 2; }\n"
        "export function c3(a) { return flag === true ? 1 : 2; }\n"
        "export function same(a) { count = count + a; return count; }\n"
        "export function cws(a) { let f = 0; const g = () => { f = a; }; g(); return f; }\n",
        "let count = 0;\n"
        "let flag = true;\n"
        "export function inc(a) { return 0; }\n"
        "export function cw(a) { let f = 0; const g = () => { f = a; }; g(); return 0; }\n"
        "export function c1(a) { return 2; }\n"
        "export function c3(a) { return 2; }\n"
        "export function same(a) { count += a; return count; }\n"
        "export function cws(a) { let f = 0; const g = () => { f = a; }; g(); return a; }\n");
    for (const char* n : {"cw", "c1", "c3"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
    }
    // A module variable one version writes: not equivalent (the replay
    // does not see module variables, so it is not a counterexample).
    const auto* inc = equivOf(rep, "inc");
    REQUIRE(inc);
    CHECK_MESSAGE(inc->status != check::EquivStatus::Equivalent, inc->detail);
    CHECK_MESSAGE(inc->status != check::EquivStatus::Bounded, inc->detail);
    for (const char* n : {"same", "cws"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("an argument keeps its kind into a call, and a parameter tested for undefined may be it") {
    auto rep = check::proveSourceEquiv(
        "function g(a) { return a === 1; }\n"
        "export function f1() { return g(true); }\n"
        "export function f3(x) { return g(x > 2); }\n"
        "export function step(dt) { if (dt === undefined) throw new TypeError('dt'); return dt * 2; }\n"
        "export function c1(x) { return x === undefined ? 0 : x; }\n"
        "export function c3(x) { return x ?? 3; }\n"
        "export function c5(x) { return x === undefined ? 9 : x + 1; }\n"
        "export function d2(x) { return x == null ? 1 : x + 1; }\n"
        "export function d4(x, y) { return (x ?? 3) + y; }\n"
        "export function d5(x) { return typeof x === 'undefined' ? 7 : x; }\n"
        "export function d6(x) { return x == null ? 1 : x + 1; }\n"
        "export function u(a) { const t = typeof a; return typeof a === 'undefined' ? 9 : (t === 'object' ? 1 : 0); }\n"
        "export function n1(x) { return x === undefined ? x + 1 : 0; }\n"
        "export function n2(x) { return x === undefined ? (x | 0) + 1 : 0; }\n"
        "export function m1(x) { if (x === null) return -1; return x * 2; }\n"
        "export function t1(x) { return (x ?? 0) || 5; }\n"
        "export function t2(x) { if (x === undefined) throw 0; return x | 0; }\n",
        "function g(a) { return a === 1; }\n"
        "export function f1() { return g(1); }\n"
        "export function f3(x) { return g(x > 2 ? 1 : 0); }\n"
        "export function step(dt) { return (dt === undefined ? 0 : dt) * 2; }\n"
        "export function c1(x) { return x == null ? 0 : x; }\n"
        "export function c3(x) { return x === undefined ? 3 : x; }\n"
        "export function c5(x) { return x == null ? 9 : x + 1; }\n"
        "export function d2(x) { return x === null || x === undefined ? 1 : 1 + x; }\n"
        "export function d4(x, y) { return (x === null || x === undefined ? 3 : x) + y; }\n"
        "export function d5(x) { return x === undefined ? 7 : x; }\n"
        "export function d6(x) { return x === undefined ? 1 : x + 1; }\n"
        "export function u(a) { const t = typeof a; return t === 'object' ? 1 : 0; }\n"
        "export function n1(x) { return x === undefined ? x + 2 : 0; }\n"
        "export function n2(x) { return x === undefined ? (x | 0) + 2 : 0; }\n"
        "export function m1(x) { if (x === null) return -1; return x + x; }\n"
        "export function t1(x) { return x || 5; }\n"
        "export function t2(x) { if (x === undefined) throw 0; return x >> 0; }\n");
    for (const char* n : {"f1", "f3", "step", "c1", "c3", "c5", "u", "n2"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
    }
    // null + 1 is 1, so d6 is the same at null too; undefined and null are
    // false (t1); what follows a throw on undefined never sees it (t2).
    for (const char* n : {"d2", "d4", "d5", "d6", "t1", "t2"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    // NaN either way at undefined: no counterexample. And as integers an
    // undefined's arithmetic is not proven (any int32 is not NaN).
    for (const char* n : {"n1", "m1"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Unknown, n, ": ", f->detail);
    }
    const auto* n2 = equivOf(rep, "n2");
    REQUIRE(n2);
    CHECK(n2->oldReturnValue == 1);
    CHECK(n2->newReturnValue == 2);
    const auto* step = equivOf(rep, "step");
    REQUIRE(step);
    REQUIRE(step->argKinds.size() == 1);
    CHECK(step->argKinds[0] == 2);
    CHECK(step->oldThrows);
    CHECK(!step->newThrows);
    const auto* c1 = equivOf(rep, "c1");
    REQUIRE(c1);
    REQUIRE(c1->argKinds.size() == 1);
    CHECK(c1->argKinds[0] == 3);
    CHECK(c1->oldReturnKind == 3);
    CHECK(rep.renderText().find("x = null) -> old = null, new = 0") != std::string::npos);
}

TEST_CASE("a host object's method is not the module's function of its name") {
    auto rep = check::proveSourceEquiv(
        "export function reg(a, cb) { if (typeof cb !== 'function') throw 0; return host.api.reg(a); }\n",
        "export function reg(a, cb) { if (typeof cb !== 'function') throw 0; return host.api.reg(a, a > 0); }\n");
    const auto* f = equivOf(rep, "reg");
    REQUIRE(f);
    CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, f->detail);
    CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, f->detail);
    CHECK(f->detail.find("host.api.reg") != std::string::npos);

    // The same call taken as the host's: the module never gives `host`
    // anything, so its `reg` cannot be there.
    auto same = check::proveSourceEquiv(
        "export function reg(a) { return host.api.reg(a | 0); }\n",
        "export function reg(a) { return host.api.reg(a >> 0); }\n");
    const auto* s = equivOf(same, "reg");
    REQUIRE(s);
    CHECK_MESSAGE(s->status == check::EquivStatus::Equivalent, s->detail);

    // A module that hands `host` to a call may have put its `reg` there.
    auto given = check::proveSourceEquiv(
        "export function reg(a) { return host.api.reg(a | 0); }\nexport function put() { install(host, reg); }\n",
        "export function reg(a) { return host.api.reg(a >> 0); }\nexport function put() { install(host, reg); }\n");
    const auto* g = equivOf(given, "reg");
    REQUIRE(g);
    CHECK_MESSAGE(g->status == check::EquivStatus::Unknown, g->detail);
}

TEST_CASE("an operation on a call outside's result is a function of it, the same in both versions") {
    auto rep = check::proveSourceEquiv(
        "export function s1(x) { const r = host.f(x); return r + 1; }\n"
        "export function s2(x) { const r = host.f(x); return 'id:' + r; }\n"
        "export function s3(x) { const r = host.f(x); return (r | 0) + x * 2; }\n"
        "export function s4(x) { const r = host.f(x); return (r >> 2) & 255; }\n"
        "export function d1(x) { const r = host.f(x); return r + 1; }\n"
        "export function d2(x) { const r = host.f(x); return -r; }\n"
        "export function d3(x) { const r = host.f(x); const t = r | 0; return 5; }\n",
        "export function s1(x) { const r = host.f(x); const t = r + 1; return t; }\n"
        "export function s2(x) { const r = host.f(x); return 'id:' + r; }\n"
        "export function s3(x) { const r = host.f(x); return (r | 0) + x + x; }\n"
        "export function s4(x) { const r = host.f(x); return ((r | 0) >> 2) & 0xff; }\n"
        "export function d1(x) { const r = host.f(x); return 1 + r; }\n"     // '1' + r is not r + '1'
        "export function d2(x) { const r = host.f(x); return 0 - r; }\n"     // -0
        "export function d3(x) { const r = host.f(x); return 5; }\n");       // r | 0 throws for a BigInt
    for (const char* n : {"s1", "s2", "s3", "s4"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a function stored where a call outside reaches it, or handed to one, is not taken for its counterpart") {
    // A different function published (defineProperty) or left where the host
    // can reach it is a difference the calls' arguments do not show.
    const char* oldSrc =
        "const obj = { h: function (v) { return v + 1; } };\n"
        "host.obj = obj;\n"
        "export function d1(x) { host.g(); return obj.h(x); }\n"
        "export function d2(x) { host.g(); const fn = obj.h; return fn(x); }\n"
        "export function d3(x) { obj.k = function (v) { return v + 1; }; host.g(); return obj.k(x); }\n"
        "export function d4(p) { Object.defineProperty(p, 'm', { value: function (v) { return v + 1; } }); return 1; }\n"
        "export function d5(o) { o.cb = function (v) { return v + 1; }; return 1; }\n"
        "export function d6() { return function (v) { return v + 1; }; }\n"
        "export function s1(o, x) { o.cb = function (v) { return v * 3; }; return x * 2; }\n";
    std::string newSrc = oldSrc;
    for (size_t p; (p = newSrc.find("v + 1")) != std::string::npos;) newSrc.replace(p, 5, "v + 2");
    newSrc.replace(newSrc.find("return x * 2"), 12, "return x + x");
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    {
        // The function it hands on is the same: the proof stands.
        const auto* f = equivOf(rep, "s1");
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, "s1: ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3", "d4", "d5", "d6"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a function init leaves where the host reaches it may come back from any later call outside") {
    // listen.js: init (an IIFE) publishes `open`; a call outside `apps` makes
    // may return it, so `apps` holds only where `open` does. And a function
    // init gives the host may come back from a later call (`get`).
    const char* oldSrc =
        "(function () {\n"
        "  const ns = {};\n"
        "  Object.defineProperty(ns, 'open', { value: function open(s) { return host.make(s); } });\n"
        "  Object.defineProperty(ns, 'apps', { value: function apps() { return { n: host.apps() }; } });\n"
        "  host.ns = ns;\n"
        "})();\n"
        "host.register(function cb(v) { return v + 1; });\n"
        "export function get(x) { return host.get()(x); }\n";
    std::string newSrc = oldSrc;
    newSrc.replace(newSrc.find("return host.make(s)"), 19, "const t = host.make(s); t.k = 1; return t");
    newSrc.replace(newSrc.find("v + 1"), 5, "v + 2");
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"apps", "get"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("an object module init makes is no call's to change until it escapes") {
    // mesh.js: `for (...; i < names.length; ...) ns[names[i]] = ...` writes a
    // global each time round (a setter: a call outside); `names`, which init
    // keeps to itself, keeps its length. One stored where the host reaches it,
    // given to a call, or held by a function given to one may be changed.
    auto make = [](const char* escape, const char* ret) {
        return std::string("(function () {\n"
                           "  const o = { a: 1 };\n  ") + escape + "\n"
               "  host.f();\n"
               "  const v = o.a;\n"
               "  host.g = function g() { return " + ret + "; };\n"
               "})();\n";
    };
    {
        auto rep = check::proveSourceEquiv(make("", "v"), make("", "1"));
        const auto* f = equivOf(rep, "g");
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, "kept: ", f->detail);
    }
    for (const char* escape : {"host.o = o;", "globalThis.keep = o;", "host.take(o);", "host.cb(() => o);",
                               "const r = host.box(); r.child = o;"}) {
        auto rep = check::proveSourceEquiv(make(escape, "v"), make(escape, "1"));
        const auto* f = equivOf(rep, "g");
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, escape, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, escape, ": ", f->detail);
    }
}

TEST_CASE("an element written at an unknown index is what a read of any index it may be gives") {
    // `a[0] = 1; a[i] = 2; return a[0]` is 2 where i is 0: the write at the
    // unknown index was not seen by a later read of a known one (or of the
    // same unknown one after another), and `return 1` was proven the same.
    const char* oldSrc =
        "export function argArr(a, i) { a[0] = 1; a[i] = 2; return a[0]; }\n"
        "export function localArr(i) { const a = [0, 0, 0]; a[0] = 1; a[i] = 2; return a[0]; }\n"
        "export function objField(o, i) { o.x = [5, 6]; o.x[0] = 1; o.x[i] = 2; return o.x[0]; }\n"
        "export function symThenSym(a, i, j) { a[i] = 1; a[j] = 2; return a[i]; }\n"
        "export function constThenSym(a, i) { a[i] = 1; a[0] = 2; return a[i]; }\n";
    std::string newSrc = oldSrc;
    for (const char* r : {"return a[0];", "return o.x[0];", "return a[i];"}) {
        for (size_t p; (p = newSrc.find(r)) != std::string::npos;) newSrc.replace(p, std::strlen(r), "return 1;");
    }
    newSrc.replace(newSrc.find("a[0] = 2; return 1;"), 19, "a[0] = 2; return 0 + 1;");
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"argArr", "localArr", "objField", "symThenSym", "constThenSym"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    // Each against itself: proven.
    auto self = check::proveSourceEquiv(oldSrc, oldSrc);
    for (const char* n : {"argArr", "localArr", "objField", "symThenSym", "constThenSym"}) {
        const auto* f = equivOf(self, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("module init's test of a host value merges its arms: what either arm did is still compared") {
    auto notEq = [](const char* a, const char* b, const char* fn) {
        auto rep = check::proveSourceEquiv(a, b);
        const auto* r = equivOf(rep, fn);
        REQUIRE(r);
        CHECK_MESSAGE(r->status != check::EquivStatus::Equivalent, fn, ": ", r->detail);
        CHECK_MESSAGE(r->status != check::EquivStatus::Bounded, fn, ": ", r->detail);
        auto self = check::proveSourceEquiv(a, a);
        const auto* s = equivOf(self, fn);
        REQUIRE(s);
        CHECK_MESSAGE(s->status == check::EquivStatus::Equivalent, fn, " (self): ", s->detail);
    };
    // A variable one arm sets.
    notEq("let n = 0;\n"
          "function A() { return 1; }\n"
          "{ const p = globalThis.AProto; if (p !== undefined) { Object.setPrototypeOf(p, A.prototype); n = 1; } }\n"
          "export function f() { return n; }\n",
          "let n = 0;\n"
          "function A() { return 1; }\n"
          "{ const p = globalThis.AProto; if (p !== undefined) { Object.setPrototypeOf(p, A.prototype); n = 2; } }\n"
          "export function f() { return n; }\n",
          "f");
    // A call outside one arm makes.
    notEq("{ const p = globalThis.AProto; if (p !== undefined) globalThis.poke(p); }\n"
          "export function g() { return globalThis.ext(); }\n",
          "{ const p = globalThis.AProto; if (p !== undefined) globalThis.other(p); }\n"
          "export function g() { return globalThis.ext(); }\n",
          "g");
    // A prototype one arm sets (the host may read it in any call).
    notEq("function A() { return 1; }\nfunction B() { return 2; }\n"
          "{ const p = globalThis.AProto; if (p !== undefined) Object.setPrototypeOf(p, A.prototype); }\n"
          "export function h() { return globalThis.ext(); }\n",
          "function A() { return 1; }\nfunction B() { return 2; }\n"
          "{ const p = globalThis.AProto; if (p !== undefined) Object.setPrototypeOf(p, B.prototype); }\n"
          "export function h() { return globalThis.ext(); }\n",
          "h");
}

TEST_CASE("a fraction module init holds is compared as the number it is (as doubles)") {
    const char* a = "const D = { s: 0.3, n: 2 };\n"
                    "export function f() { return D.s; }\nexport function g(p) { return p + D.n; }\n";
    const char* b = "const D = { s: 0.4, n: 2 };\n"
                    "export function f() { return D.s; }\nexport function g(p) { return p + D.n; }\n";
    auto self = check::proveSourceEquiv(a, a);
    for (const char* n : {"f", "g"}) {
        const auto* r = equivOf(self, n);
        REQUIRE(r);
        CHECK_MESSAGE((r->status == check::EquivStatus::Equivalent || r->status == check::EquivStatus::Bounded), n,
                      ": ", r->detail);
    }
    auto diff = check::proveSourceEquiv(a, b);
    const auto* f = equivOf(diff, "f");
    REQUIRE(f);
    CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, "f: ", f->detail);
    CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, "f: ", f->detail);
}

TEST_CASE("a destructuring and a for-of are followed: the same reads are the same, other reads are not") {
    const char* a = "export function f(box) { const [x, y, w] = box; return x + y * w; }\n"
                    "export function s(xs) { let t = 0; for (const v of xs) t += v; return t; }\n"
                    "export function g(o) { const [p] = o; return 1; }\n";
    auto self = check::proveSourceEquiv(a, a);
    for (const char* n : {"f", "s", "g"}) {
        const auto* r = equivOf(self, n);
        REQUIRE(r);
        CHECK_MESSAGE((r->status == check::EquivStatus::Equivalent || r->status == check::EquivStatus::Bounded), n,
                      ": ", r->detail);
    }
    // Other elements, and another sum: not the same. (A destructuring left
    // out is taken as a read of a parameter left out is: a parameter is a
    // value its reads can be made of.)
    const char* b = "export function f(box) { const [y, x, w] = box; return x + y * w; }\n"
                    "export function s(xs) { let t = 0; for (const v of xs) t += 2 * v; return t; }\n"
                    "export function g(o) { const [p] = o; return 1; }\n";
    auto diff = check::proveSourceEquiv(a, b);
    for (const char* n : {"f", "s"}) {
        const auto* r = equivOf(diff, n);
        REQUIRE(r);
        CHECK_MESSAGE(r->status != check::EquivStatus::Equivalent, n, ": ", r->detail);
        CHECK_MESSAGE(r->status != check::EquivStatus::Bounded, n, ": ", r->detail);
    }
}

TEST_CASE("a typed array made of a length keeps it through calls outside; one over a host's buffer does not") {
    auto fixedRep = check::proveSourceEquiv(
        "const E = new Float64Array(3);\nexport function f() { globalThis.ext(E); return E.length; }\n",
        "const E = new Float64Array(3);\nexport function f() { globalThis.ext(E); return 3; }\n");
    const auto* f = equivOf(fixedRep, "f");
    REQUIRE(f);
    CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, "f: ", f->detail);
    // (A resizable buffer's view tracks its length.)
    auto bufRep = check::proveSourceEquiv(
        "const B = new Float64Array(globalThis.buf); const n = B.length;\n"
        "export function g() { globalThis.ext(B); return B.length; }\n",
        "const B = new Float64Array(globalThis.buf); const n = B.length;\n"
        "export function g() { globalThis.ext(B); return n; }\n");
    // Each side of a branch makes its first object: a typed array on one, an
    // array (whose length a call may change) on the other.
    auto sides = check::proveSourceEquiv(
        "export function h(c) { const a = c ? new Float64Array(2) : [1, 2]; globalThis.ext(a); return a.length; }\n",
        "export function h(c) { const a = c ? new Float64Array(2) : [1, 2]; globalThis.ext(a); return 2; }\n");
    const auto* h = equivOf(sides, "h");
    REQUIRE(h);
    CHECK_MESSAGE(h->status != check::EquivStatus::Equivalent, "h: ", h->detail);
    // One arm makes a typed array, the other nothing; an array made after
    // the join is another object (its length a call may change).
    auto after = check::proveSourceEquiv(
        "export function k(c) { if (c) { globalThis.keep = new Float64Array(2); }\n"
        "  const a = [1, 2]; globalThis.ext(a); return a.length; }\n",
        "export function k(c) { if (c) { globalThis.keep = new Float64Array(2); }\n"
        "  const a = [1, 2]; globalThis.ext(a); return 2; }\n");
    const auto* k = equivOf(after, "k");
    REQUIRE(k);
    CHECK_MESSAGE(k->status != check::EquivStatus::Equivalent, "k: ", k->detail);
    const auto* g = equivOf(bufRep, "g");
    REQUIRE(g);
    CHECK_MESSAGE(g->status != check::EquivStatus::Equivalent, "g: ", g->detail);
    CHECK_MESSAGE(g->status != check::EquivStatus::Bounded, "g: ", g->detail);
}

TEST_CASE("a function's prototype is its own object, and setting an object's prototype is not nothing") {
    // `A.prototype` was undefined, the same as `B.prototype`.
    auto store = check::proveSourceEquiv(
        "function A() { return 1; }\nfunction B() { return 2; }\nglobalThis.P = A.prototype;\n"
        "export function k() { return globalThis.ext(); }\n",
        "function A() { return 1; }\nfunction B() { return 2; }\nglobalThis.P = B.prototype;\n"
        "export function k() { return globalThis.ext(); }\n");
    const auto* k = equivOf(store, "k");
    REQUIRE(k);
    CHECK_MESSAGE(k->status != check::EquivStatus::Equivalent, "k: ", k->detail);
    // `Object.setPrototypeOf(o, p)` was taken to change nothing.
    auto inFn = check::proveSourceEquiv(
        "function A() { return 1; }\nfunction B() { return 2; }\n"
        "export function f(o) { Object.setPrototypeOf(o, A.prototype); return 0; }\n",
        "function A() { return 1; }\nfunction B() { return 2; }\n"
        "export function f(o) { Object.setPrototypeOf(o, B.prototype); return 0; }\n");
    const auto* f = equivOf(inFn, "f");
    REQUIRE(f);
    CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, "f: ", f->detail);
    CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, "f: ", f->detail);
}

TEST_CASE("a field of a host global is what the host holds, unknown and the same in both; a write to one is compared") {
    // `globalThis.count` read as the constant 1 (the value a method
    // reference was given), so `globalThis.count > 9 ? 1 : 0` was proven
    // `0`; and `__fn_globalThis` was the function's own object, so a write
    // to `globalThis.flag` was never compared.
    const char* oldSrc =
        "const s = globalThis.label; const n = s.length;\n"
        "export function far() { return n > 9 ? 1 : 0; }\n"
        "export function inFn() { return globalThis.count > 9 ? 1 : 0; }\n"
        "export function sum() { return globalThis.count + 0; }\n"
        "export function setG(x) { globalThis.flag = x; return 1; }\n"
        "export function setM(x) { Math.extra = x; return 1; }\n"
        "export function plain(a) { return a + 1; }\n";
    const char* newSrc =
        "const s = globalThis.label; const n = s.length;\n"
        "export function far() { return 0; }\n"
        "export function inFn() { return 0; }\n"
        "export function sum() { return 1; }\n"
        "export function setG(x) { globalThis.flag = x + 1; return 1; }\n"
        "export function setM(x) { Math.extra = x + 1; return 1; }\n"
        "export function plain(a) { return a + 1; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"far", "inFn", "sum", "setG", "setM"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    // Inits that differ only past the bound: the old one's branch folds away
    // under it, so the worlds the functions' calls are made over are alike.
    const char* worldOld =
        "const s = globalThis.label; if (s.length > 9) globalThis.poke(1);\n"
        "export function g() { globalThis.ext(); return 1; }\n";
    const char* worldNew =
        "const s = globalThis.label;\n"
        "export function g() { globalThis.ext(); return 1; }\n";
    auto world = check::proveSourceEquiv(worldOld, worldNew);
    const auto* g = equivOf(world, "g");
    REQUIRE(g);
    CHECK_MESSAGE(g->status != check::EquivStatus::Equivalent, "g: ", g->detail);

    auto self = check::proveSourceEquiv(oldSrc, oldSrc);
    for (const char* n : {"far", "inFn", "sum", "setG", "setM", "plain"}) {
        const auto* f = equivOf(self, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("where the inits make their objects differently, only a store of the function's own to one is refused") {
    // vision_wildlife.js squareInput: a call outside on one path only left
    // `wl.DEFAULTS` joined with what init put there; a string init made has
    // its characters among the writes. Neither is a store of the function's.
    const char* oldSrc =
        "const cfg = { a: 1 }; globalThis.cfg = cfg;\n"
        "export function left(x) { if (x > 0) globalThis.poke(); return 1; }\n"
        "export function stored(x) { cfg.a = x; return 1; }\n";
    const char* newSrc =
        "const extra = { z: 0 }; globalThis.extra = extra;\n"
        "const cfg = { a: 1 }; globalThis.cfg = cfg;\n"
        "export function left(x) { if (x > 0) globalThis.poke(); return 1; }\n"
        "export function stored(x) { cfg.a = x; return 1; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    const auto* left = equivOf(rep, "left");
    REQUIRE(left);
    CHECK_MESSAGE(left->detail.find("make differently") == std::string::npos, "left: ", left->detail);
    const auto* stored = equivOf(rep, "stored");
    REQUIRE(stored);
    CHECK_MESSAGE(stored->status != check::EquivStatus::Equivalent, "stored: ", stored->detail);
    CHECK_MESSAGE(stored->status != check::EquivStatus::Bounded, "stored: ", stored->detail);

    // Two objects alike, made in the other order: `__mod_0` is `a` in one
    // and `b` in the other, and the host holds each where it can tell them.
    const char* swapOld =
        "const a = { v: 1 }; const b = { v: 1 };\n"
        "globalThis.keepA = a; globalThis.keepB = b;\n"
        "export function branchy(x) { if (x > 0) globalThis.ext(a); return 1; }\n"
        "export function straight(x) { globalThis.ext(a); return 1; }\n"
        "export function readBack(x) { if (x > 0) globalThis.ext(); return a.v; }\n";
    const char* swapNew =
        "const b = { v: 1 }; const a = { v: 1 };\n"
        "globalThis.keepA = a; globalThis.keepB = b;\n"
        "export function branchy(x) { if (x > 0) globalThis.ext(b); return 1; }\n"
        "export function straight(x) { globalThis.ext(b); return 1; }\n"
        "export function readBack(x) { if (x > 0) globalThis.ext(); return b.v; }\n";
    auto swap = check::proveSourceEquiv(swapOld, swapNew);
    for (const char* n : {"branchy", "straight", "readBack"}) {
        const auto* f = equivOf(swap, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a product that may pass 2^53 is compared over doubles where the strings made meet no +") {
    // vision_wildlife.js squareInput: `side * side * 4` with a string literal
    // in the function ('area'); no `+` a string could reach.
    const char* oldSrc =
        "export function sq(w, h) { const side = Math.min(w, h); const f = side > 8 ? 'area' : 'cubic';\n"
        "  return { n: side * side * 4, f }; }\n"
        "export function pick(x) { const s = x > 0 ? 'abc' : 'abd'; return s === 'abc' ? x * x * x * x : 0; }\n"
        "export function cat(x) { const s = x > 0 ? 'a' : 'b'; return s + x * x * x * x; }\n";
    const char* newSrc =
        "export function sq(w, h) { const side = Math.min(w, h); const f = side > 8 ? 'area' : 'cubic';\n"
        "  return { n: 4 * side * side, f }; }\n"
        "export function pick(x) { const s = x > 0 ? 'abc' : 'abd'; return s === 'abd' ? x * x * x * x : 0; }\n"
        "export function cat(x) { const s = x > 0 ? 'a' : 'b'; return s + x * x * x * x * 1; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    const auto* pick = equivOf(rep, "pick");
    REQUIRE(pick);
    CHECK_MESSAGE(pick->status != check::EquivStatus::Equivalent, "pick: ", pick->detail);
    CHECK_MESSAGE(pick->status != check::EquivStatus::Bounded, "pick: ", pick->detail);
    const auto* sq = equivOf(rep, "sq");
    REQUIRE(sq);
    CHECK_MESSAGE(sq->detail.find("2^53") == std::string::npos, "sq: ", sq->detail);
}

TEST_CASE("a boolean, undefined or null written at an unknown index is that kind wherever a read may meet it") {
    const char* oldSrc =
        "export function symNull(a, i) { a[i] = null; return a[0] === null ? 1 : 0; }\n"
        "export function symThenConst(a, i) { a[i] = null; a[0] = 0; return a[i] === null ? 1 : 0; }\n"
        "export function symLeft(a, i) { a[i] = true; return 1; }\n"
        "export function constThenSym(a, i) { a[0] = null; a[i] = 0; return a[0] === null ? 1 : 0; }\n";
    const char* newSrc =
        "export function symNull(a, i) { a[i] = null; return 0; }\n"
        "export function symThenConst(a, i) { a[i] = null; a[0] = 0; return 1; }\n"
        "export function symLeft(a, i) { a[i] = 1; return 1; }\n"
        "export function constThenSym(a, i) { a[0] = null; a[i] = 0; return 1; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"symNull", "symThenConst", "symLeft", "constThenSym"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    auto self = check::proveSourceEquiv(oldSrc, oldSrc);
    for (const char* n : {"symNull", "symThenConst", "symLeft", "constThenSym"}) {
        const auto* f = equivOf(self, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("an object the function makes and returns is compared by what its fields hold, kinds too") {
    // `{x: null}` and `{x: 0}` returned were proven the same: the value of
    // null is 0, and the returned object's fields were compared by value.
    const char* oldSrc =
        "export function retObj() { const o = { x: null }; return o; }\n"
        "export function retNested() { const o = { y: { x: true } }; return o; }\n"
        "export function retKey(k) { const o = {}; o[k] = undefined; return o; }\n";
    const char* newSrc =
        "export function retObj() { const o = { x: 0 }; return o; }\n"
        "export function retNested() { const o = { y: { x: 1 } }; return o; }\n"
        "export function retKey(k) { const o = {}; o[k] = 0; return o; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"retObj", "retNested", "retKey"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    auto self = check::proveSourceEquiv(oldSrc, oldSrc);
    for (const char* n : {"retObj", "retNested"}) {
        const auto* f = equivOf(self, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("a field of what a call outside left in a field is read as a call outside") {
    // vision_wildlife.js weighBurst: `const s = burst.species; s.share` after
    // a Map's get: the object in the field is the host's to have replaced.
    const char* oldSrc =
        "export function same(b, t) { host.g(); const s = b.species; return s && s.share; }\n"
        "export function alias(b) { const s0 = b.species; host.g(); s0.x = 1; return b.species.x; }\n";
    const char* newSrc =
        "export function same(b, t) { host.g(); const k = t; const s = b.species; return s && s.share; }\n"
        "export function alias(b) { const s0 = b.species; host.g(); s0.x = 2; return b.species.x; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    const auto* same = equivOf(rep, "same");
    REQUIRE(same);
    CHECK_MESSAGE(same->status == check::EquivStatus::Equivalent, "same: ", same->detail);
    // b.species may still be s0: what was written to it is read.
    const auto* alias = equivOf(rep, "alias");
    REQUIRE(alias);
    CHECK_MESSAGE(alias->status != check::EquivStatus::Equivalent, "alias: ", alias->detail);
    CHECK_MESSAGE(alias->status != check::EquivStatus::Bounded, "alias: ", alias->detail);
}

TEST_CASE("a method's parameter is not taken for an instance of a class of its module") {
    // scene.js: setBaseColorTexture(src) tests `src instanceof SceneGraph`
    // in a module of two classes; src taken for one hid the branch after it.
    const char* oldSrc =
        "function SceneNode() { throw new TypeError('no'); }\n"
        "function SceneGraph() { throw new TypeError('no'); }\n"
        "Object.setPrototypeOf(host.nodeProto, SceneNode.prototype);\n"
        "Object.setPrototypeOf(host.graphProto, SceneGraph.prototype);\n"
        "SceneNode.prototype.setTex = function setTex(src) {\n"
        "    const scn = src._scene || (src instanceof SceneGraph ? src : null);\n"
        "    if (scn) return 1;\n"
        "    return src.width;\n"
        "};\n"
        "export function f(src) { return src instanceof SceneGraph ? 1 : src.width; }\n";
    std::string newSrc = oldSrc;
    for (size_t p; (p = newSrc.find("return src.width")) != std::string::npos;) newSrc.replace(p, 16, "return 99");
    newSrc.replace(newSrc.find(": src.width"), 11, ": 99");
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"setTex", "f"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a function made by another function does not read that function's variables as the module's") {
    const char* oldSrc =
        "let m = 0;\n"
        "export function make(n) { return { add(x) { return n + x; } }; }\n"
        "export function make2(opts) { const n = opts.n; return function add2(x) { return n + x; }; }\n"
        "export function make3(n) { return function add3(x) { return m + x; }; }\n"
        "export function bump() { m = m + 1; return m; }\n";
    const char* newSrc =
        "let m = 0;\n"
        "export function make(n) { return { add(x) { return n * 0 + x; } }; }\n"
        "export function make2(opts) { const n = opts.n; return function add2(x) { return x; }; }\n"
        "export function make3(n) { return function add3(x) { return x + m; }; }\n"
        "export function bump() { m = m + 1; return m; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"make", "Object.add", "add2"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    const auto* a3 = equivOf(rep, "add3");   // the module's m, past make3's scope
    REQUIRE(a3);
    CHECK_MESSAGE(a3->status == check::EquivStatus::Equivalent, a3->detail);

    // What it shares with its maker is an input, the same in both versions;
    // a function its maker keeps in a const it set before making it is that
    // function.
    const char* oldCap =
        "export function make(n, cb, s) {\n"
        "    const twice = (v) => v * 2;\n"
        "    return {\n"
        "        s1(x) { return n + x; },\n"
        "        s2(x) { return twice(x) + n; },\n"
        "        d1(x) { return typeof n === 'string' ? 1 : 2; },\n"
        "        d2(x) { return Array.isArray(n) ? 1 : 2; },\n"
        "        d3(x) { return n === 'a' ? 1 : 2; },\n"
        "        d4(x) { return n.toUpperCase(); },\n"
        "        d5(x) { return cb(x); },\n"
        "        d6(x) { return s + 'a'; },\n"
        "        d7(x) { return n === undefined ? 1 : 2; },\n"
        "        d8(x) { n = x; return 1; },\n"
        "    };\n"
        "}\n";
    const char* newCap =
        "export function make(n, cb, s) {\n"
        "    const twice = (v) => v * 2;\n"
        "    return {\n"
        "        s1(x) { return x + n; },\n"
        "        s2(x) { return n + twice(x); },\n"
        "        d1(x) { return 2; },\n"
        "        d2(x) { return 2; },\n"
        "        d3(x) { return 2; },\n"
        "        d4(x) { return n.toLowerCase(); },\n"
        "        d5(x) { return cb(x + 1); },\n"
        "        d6(x) { return 'a' + s; },\n"
        "        d7(x) { return 2; },\n"
        "        d8(x) { n = x + 1; return 1; },\n"
        "    };\n"
        "}\n";
    auto cap = check::proveSourceEquiv(oldCap, newCap);
    for (const char* n : {"Object.s1", "Object.s2"}) {
        const auto* f = equivOf(cap, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"Object.d1", "Object.d2", "Object.d3", "Object.d4", "Object.d5", "Object.d6",
                          "Object.d7", "Object.d8"}) {
        const auto* f = equivOf(cap, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a function given to a call outside is compared as that function, and what it may set is unknown after") {
    const char* oldSrc =
        "let total = 0;\n"
        "export function s1(x) { const r = host.list(x); return r.map((v) => v * 2); }\n"
        "export function s2(x) { const r = host.list(x); return r.filter((v) => v > 1).length; }\n"
        "export function s3(x) { let n = 0; host.list(x).forEach((v) => { n = n + 1; }); return n; }\n"
        "export function d1(x) { const r = host.list(x); return r.map((v) => v * 2); }\n"
        "export function d2(x) { let n = 0; host.list(x).forEach((v) => { n = n + 1; }); return n; }\n"
        "export function d3(x) { const before = total; host.list(x).forEach((v) => { total = total + v; }); return total; }\n"
        "export function d4(x) { const o = { c: 0 }; host.list(x).forEach((v) => { o.c = o.c + 1; }); return o.c; }\n";
    const char* newSrc =
        "let total = 0;\n"
        "export function s1(x) { const r = host.list(x); return r.map((v) => 2 * v); }\n"
        "export function s2(x) { const r = host.list(x); const k = r.filter((v) => 1 < v); return k.length; }\n"
        "export function s3(x) { let n = 0; host.list(x).forEach((v) => { n = n + 1; }); const m = n; return m; }\n"
        "export function d1(x) { const r = host.list(x); return r.map((v) => v * 3); }\n"
        "export function d2(x) { let n = 0; host.list(x).forEach((v) => { n = n + 1; }); return 0; }\n"
        "export function d3(x) { const before = total; host.list(x).forEach((v) => { total = total + v; }); return before; }\n"
        "export function d4(x) { const o = { c: 0 }; host.list(x).forEach((v) => { o.c = o.c + 1; }); return 0; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"s1", "s2", "s3"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3", "d4"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("what a function given to a call outside reads, a field after a call, and == with a string are not taken as fixed") {
    const char* oldSrc =
        "export function a1(x) { let n = 0; const k = x + 1; host.list(x).forEach((v) => { n = n + v * k; }); return n; }\n"
        "export function a2(x) { let n = 0; const h = (v) => v * 2; host.list(x).forEach((v) => { n = n + h(v); }); return n; }\n"
        "export function a3(x) { const k = x + 1; return host.list(x).map((v) => v * k); }\n"
        "export function a4(x) { let n = 0; host.each(x, { f: (v) => { n = n + 1; } }); return n; }\n"
        "export function a6(o) { const a = o.k === undefined; host.f(o); return a; }\n"
        "export function a7(o) { const a = o.type === 'a'; host.f(o); return a; }\n"
        "export function a8(o) { return o == '5' ? 1 : 2; }\n"
        "export function mk1(x) { let g; const r = () => (g ? g(1) : 0); g = (v) => v + 1; return r; }\n"
        "export function mk2(x) { var g; const r = () => (g ? g(1) : 0); if (x > 0) g = (v) => v + 1; return r; }\n";
    const char* newSrc =
        "export function a1(x) { let n = 0; const k = x + 2; host.list(x).forEach((v) => { n = n + v * k; }); return n; }\n"
        "export function a2(x) { let n = 0; const h = (v) => v * 3; host.list(x).forEach((v) => { n = n + h(v); }); return n; }\n"
        "export function a3(x) { const k = x + 2; return host.list(x).map((v) => v * k); }\n"
        "export function a4(x) { let n = 0; host.each(x, { f: (v) => { n = n + 1; } }); return 0; }\n"
        "export function a6(o) { host.f(o); return o.k === undefined; }\n"
        "export function a7(o) { host.f(o); return o.type === 'a'; }\n"
        "export function a8(o) { return o === '5' ? 1 : 2; }\n"
        "export function mk1(x) { let g; const r = () => g(1); g = (v) => v + 1; return r; }\n"
        "export function mk2(x) { var g; const r = () => g(1); if (x > 0) g = (v) => v + 1; return r; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"a1", "a2", "a3", "a4", "a6", "a7", "a8", "mk1", "mk2"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("module init: a variable it did not reach is not 0, forEach and regex literals are followed, a returned module object is compared in its fields") {
    const char* oldSrc =
        "const RE = /\\s+/g;\n"
        "const L = ['a', 'b'];\n"
        "let n = 0;\n"
        "L.forEach((v) => { n = n + 1; });\n"
        "const O = { a: 1 };\n"
        "export function g(x) { return n; }\n"
        "export function h(x) { return RE; }\n"
        "export function o(x) { return O; }\n"
        "export function same(x) { return O; }\n";
    const char* newSrc =
        "const RE = /\\s*/g;\n"
        "const L = ['a', 'b', 'c'];\n"
        "let n = 0;\n"
        "L.forEach((v) => { n = n + 1; });\n"
        "const O = { a: 2 };\n"
        "export function g(x) { return n; }\n"
        "export function h(x) { return RE; }\n"
        "export function o(x) { return O; }\n"
        "export function same(x) { return O; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"g", "h", "o", "same"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    auto same = check::proveSourceEquiv(oldSrc, oldSrc);
    for (const char* n : {"g", "h", "o"}) {
        const auto* f = equivOf(same, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    // An empty collection init made is the host's object, its own; init goes on past it.
    const char* wmOld = "const A = new WeakMap(); const B = new Map(); const K = 3;\n"
                        "export function f(x) { return A.get(x); }\nexport function k(x) { return K; }\n";
    const char* wmNew = "const A = new WeakMap(); const B = new Set(); const K = 3;\n"
                        "export function f(x) { return B.get(x); }\nexport function k(x) { return K; }\n";
    auto wm = check::proveSourceEquiv(wmOld, wmNew);
    const auto* wf = equivOf(wm, "f");
    const auto* wk = equivOf(wm, "k");
    REQUIRE(wf);
    REQUIRE(wk);
    CHECK_MESSAGE(wf->status != check::EquivStatus::Equivalent, wf->detail);
    CHECK_MESSAGE(wk->status == check::EquivStatus::Equivalent, wk->detail);
    // What init could not work out is each version's own, never 0 in both: a
    // fractional constant (integer mode), a variable set from a split given a
    // regex, one set after a call of a value it cannot follow; a constant set
    // once stays known.
    struct Pair { const char* oldSrc; const char* newSrc; const char* fn; bool decided; };
    const Pair pairs[] = {
        {"const K = 1.5;\nexport function g(x) { return K > 2 ? 1 : 0; }\n",
         "const K = 2.5;\nexport function g(x) { return K > 2 ? 1 : 0; }\n", "g", false},
        {"let n = 1; const r = /a/; n = 'x'.split(r).length;\nexport function g(x) { return n; }\n",
         "let n = 1; const r = /a/; n = 'xax'.split(r).length;\nexport function g(x) { return n; }\n", "g", false},
        {"const O = {a: 1}; const r = /a/; O.a = 'x'.split(r).length;\nexport function g(x) { return O.a; }\n",
         "const O = {a: 1}; const r = /a/; O.a = 'xax'.split(r).length;\nexport function g(x) { return O.a; }\n", "g",
         false},
        // (a constant set after a skipped call, from what that call set)
        {"let n = 1; function bump(a) { n = a; } bump(...[5]); const K = n + 1;\nexport function g(x) { return K; }\n",
         "let n = 1; function bump(a) { n = a; } bump(...[6]); const K = n + 1;\nexport function g(x) { return K; }\n",
         "g", false},
        {"const N = 7; let m = 1; function b(a) { m = a; } b(...[2]);\nexport function g(x) { return N; }\n",
         "const N = 8; let m = 1; function b(a) { m = a; } b(...[2]);\nexport function g(x) { return N; }\n", "g", true},
    };
    // A global the module set is read as it set it (never one fixed value in
    // both); a frozen object's fields read as they were set; a parameter's
    // field at entry is the caller's, whatever init's calls did.
    const Pair globals[] = {
        {"globalThis.foo = 5;\nexport function g(a) { return foo; }\n",
         "globalThis.foo = 6;\nexport function g(a) { return foo; }\n", "g", false},
        {"bro.x = 5;\nexport function g(a) { return bro.x; }\n", "bro.x = 6;\nexport function g(a) { return bro.x; }\n",
         "g", false},
        {"host.y = [5];\nexport function g(a) { return host.y[0]; }\n",
         "host.y = [6];\nexport function g(a) { return host.y[0]; }\n", "g", false},
        {"const ns = bro.ns; ns.v = 5;\nexport function g(a) { return bro.ns.v; }\n",
         "const ns = bro.ns; ns.v = 6;\nexport function g(a) { return bro.ns.v; }\n", "g", false},
        {"const X = Object.freeze({a: 1});\nexport function g(x) { return X.a; }\n",
         "const X = Object.freeze({a: 2});\nexport function g(x) { return X.a; }\n", "g", false},
    };
    // An operation on a value from outside of no known type is a call outside
    // named for it: decided by what it is given, never taken as equal where
    // what it does or is given differs.
    const Pair ops[] = {
        {"export function g(x) { const s = host.f(x); return s[0] + 1; }\n",
         "export function g(x) { const s = host.f(x); return 1 + s[0]; }\n", "g", false},
        {"export function g(x) { const s = host.f(x); return s[0] + 1; }\n",
         "export function g(x) { const s = host.f(x); return s[0] + 2; }\n", "g", false},
        {"const A = [1, 2];\nexport function g(x) { return A[host.i(x)]; }\n",
         "const A = [1, 3];\nexport function g(x) { return A[host.i(x)]; }\n", "g", false},
        {"export function g(x) { const s = host.f(x); s[x] = 5; return host.g(s); }\n",
         "export function g(x) { const s = host.f(x); s[x] = 6; return host.g(s); }\n", "g", false},
        // (what a local operand holds: by value, and through a merged value)
        {"export function g(x) { const L = [1, 2]; return L[host.i(x)]; }\n",
         "export function g(x) { const L = [1, 3]; return L[host.i(x)]; }\n", "g", false},
        {"export function g(c, x) { const o = {k: 1}; const s = host.f(x); const r = c ? s : o; return r.k; }\n",
         "export function g(c, x) { const o = {k: 2}; const s = host.f(x); const r = c ? s : o; return r.k; }\n", "g",
         false},
        {"export function g(c, x) { const o = {k: 1}; const s = host.f(x); return host.g(c ? s : o); }\n",
         "export function g(c, x) { const o = {k: 2}; const s = host.f(x); return host.g(c ? s : o); }\n", "g", false},
    };
    {
        // The same calls, whose keys differ only in what they may reach (a
        // module array changed): not told apart, so not a counterexample.
        auto r = check::proveSourceEquiv(
            "const A = [1, 2];\nexport function g(x) { const s = host.f(x); host.h(s); return s[0] + 1; }\n",
            "const A = [1, 3];\nexport function g(x) { const s = host.f(x); host.h(s); return s[0] + 1; }\n");
        const auto* f = equivOf(r, "g");
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Unknown, f->detail);
        // Init's calls differ, the function's do not: not told apart by them.
        auto r2 = check::proveSourceEquiv("host.a();\nexport function g(x) { return host.f(x); }\n",
                                          "host.a(); host.b();\nexport function g(x) { return host.f(x); }\n");
        const auto* f2 = equivOf(r2, "g");
        REQUIRE(f2);
        CHECK_MESSAGE(f2->status != check::EquivStatus::Counterexample, f2->detail);
        CHECK_MESSAGE(f2->status != check::EquivStatus::Equivalent, f2->detail);
        // Only a builtin's call differs: no host sees it.
        auto r3 = check::proveSourceEquiv(
            "export function g(o) { const r = new FinalizationRegistry(() => 0); o.h(); return 0; }\n",
            "export function g(o) { o.h(); return 0; }\n");
        const auto* f3 = equivOf(r3, "g");
        REQUIRE(f3);
        CHECK_MESSAGE(f3->status != check::EquivStatus::Counterexample, f3->detail);
        // A builtin that may call the host back as it runs: not told apart.
        auto r4 = check::proveSourceEquiv("export function g(o, x) { Float64Array.from(o.v); o.h(); return 0; }\n",
                                          "export function g(o, x) { o.h(); return 0; }\n");
        const auto* f4 = equivOf(r4, "g");
        REQUIRE(f4);
        CHECK_MESSAGE(f4->status != check::EquivStatus::Counterexample, f4->detail);
        // Told apart where the arguments make one call and not the other: x = 7.
        auto r5 = check::proveSourceEquiv("export function g(o, x) { if (x === 7) o.h(); return 0; }\n",
                                          "export function g(o, x) { return 0; }\n");
        const auto* f5 = equivOf(r5, "g");
        REQUIRE(f5);
        CHECK_MESSAGE(f5->status == check::EquivStatus::Counterexample, f5->detail);
        REQUIRE(f5->counterexampleArgs.size() >= 2);
        CHECK(f5->counterexampleArgs[1] == 7);
        CHECK(f5->callsDiffer == "old calls .h where new makes no more calls outside the module");
        CHECK(r5.renderJson().find("\"callsDiffer\"") != std::string::npos);
        // Spelled another way, the same function (window.host.f, o["h"],
        // f.call(o)): never told apart by the name.
        auto r6 = check::proveSourceEquiv(
            "export function a(x) { host.f(x); return 0; }\nexport function b(o) { o.h(); return 0; }\n"
            "export function c(o) { o.h(); return 0; }\n",
            "export function a(x) { window.host.f(x); return 0; }\nexport function b(o) { o[\"h\"](); return 0; }\n"
            "export function c(o) { const f = o.h; f.call(o); return 0; }\n");
        for (const auto& fn6 : r6.functions)
            CHECK_MESSAGE(fn6.status != check::EquivStatus::Counterexample, fn6.name, ": ", fn6.detail);
        // A scope a function init runs makes (an IIFE's) is its own, not the
        // module's: its `R` is not the module's `lib`, slot for slot.
        const char* iifeOld =
            "const lib = (function () { const R = ['a', 'b', 'c'];\n"
            "  function m() { return R[2] === 'c' ? 1 : 2; }\n"
            "  function g(t) { const o = {}; for (const r of R.slice(1)) o[r] = t[r] + 1; return o; }\n"
            "  return { g, m }; })();\nexport function h(t) { return lib.g(t); }\n";
        const char* iifeNew =
            "const lib = (function () { const R = ['a', 'b', 'd'];\n"
            "  function m() { return R[2] === 'c' ? 1 : 2; }\n"
            "  function g(t) { const o = {}; for (const r of R.slice(1)) o[r] = t[r] + 1; return o; }\n"
            "  return { g, m }; })();\nexport function h(t) { return lib.g(t); }\n";
        auto r8 = check::proveSourceEquiv(iifeOld, iifeNew);
        for (const auto& fn8 : r8.functions) {
            CHECK_MESSAGE(fn8.status != check::EquivStatus::Equivalent, fn8.name, ": ", fn8.detail);
            CHECK_MESSAGE(fn8.status != check::EquivStatus::Bounded, fn8.name, ": ", fn8.detail);
        }
        const auto* m8 = equivOf(r8, "m");
        REQUIRE(m8);
        CHECK_MESSAGE(m8->status == check::EquivStatus::Counterexample, m8->detail);
        auto r8s = check::proveSourceEquiv(iifeOld, iifeOld);
        for (const auto& fn8 : r8s.functions) {
            CHECK_MESSAGE(fn8.status == check::EquivStatus::Equivalent, fn8.name, ": ", fn8.detail);
        }
        // A store at a key known at run time into the object returned.
        auto r9 = check::proveSourceEquiv("export function g(k) { const o = {}; o[k] = 1; return o; }\n",
                                          "export function g(k) { const o = {}; o[k] = 2; return o; }\n");
        const auto* f9 = equivOf(r9, "g");
        REQUIRE(f9);
        CHECK_MESSAGE(f9->status != check::EquivStatus::Equivalent, f9->detail);
        auto r10 = check::proveSourceEquiv("export function g(k) { const o = {}; o[k] = 1; return o; }\n",
                                           "export function g(k) { const o = {}; o[k] = 1; return o; }\n");
        const auto* f10 = equivOf(r10, "g");
        REQUIRE(f10);
        CHECK_MESSAGE(f10->status == check::EquivStatus::Equivalent, f10->detail);
        // A call whose taking depends on what another call returned: no answer.
        auto r7 = check::proveSourceEquiv("export function g(o) { if (o.g()) o.h(); return 0; }\n",
                                          "export function g(o) { o.g(); return 0; }\n");
        const auto* f7 = equivOf(r7, "g");
        REQUIRE(f7);
        CHECK_MESSAGE(f7->status == check::EquivStatus::Unknown, f7->detail);
    }
    for (const Pair& p : ops) {
        auto r = check::proveSourceEquiv(p.oldSrc, p.newSrc);
        const auto* f = equivOf(r, p.fn);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, p.oldSrc, " -> ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, p.oldSrc, " -> ", f->detail);
        auto itself = check::proveSourceEquiv(p.oldSrc, p.oldSrc);
        const auto* s = equivOf(itself, p.fn);
        REQUIRE(s);
        CHECK_MESSAGE(s->status == check::EquivStatus::Equivalent, p.oldSrc, " (itself) -> ", s->detail);
    }
    for (const Pair& p : globals) {
        auto r = check::proveSourceEquiv(p.oldSrc, p.newSrc);
        const auto* f = equivOf(r, p.fn);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, p.oldSrc, " -> ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, p.oldSrc, " -> ", f->detail);
        auto itself = check::proveSourceEquiv(p.oldSrc, p.oldSrc);
        const auto* s = equivOf(itself, p.fn);
        REQUIRE(s);
        CHECK_MESSAGE(s->status == check::EquivStatus::Equivalent, p.oldSrc, " (itself) -> ", s->detail);
    }
    {
        auto r = check::proveSourceEquiv("host.f(1);\nexport function g(o) { return o.a; }\n",
                                         "host.f(2);\nexport function g(o) { return o.a; }\n");
        const auto* f = equivOf(r, "g");
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, f->detail);
    }
    for (const Pair& p : pairs) {
        auto r = check::proveSourceEquiv(p.oldSrc, p.newSrc);
        const auto* f = equivOf(r, p.fn);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, p.oldSrc, " -> ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, p.oldSrc, " -> ", f->detail);
        if (p.decided) CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, p.oldSrc, " -> ", f->detail);
    }
    // Init stopped short (a call it cannot follow): what it did not reach is not known.
    const char* stopOld = "const a = host.f(); const K = 3;\nexport function k(x) { return K; }\n";
    const char* stopNew = "const a = host.f(); const K = 4;\nexport function k(x) { return K; }\n";
    auto stop = check::proveSourceEquiv(stopOld, stopNew);
    const auto* k = equivOf(stop, "k");
    REQUIRE(k);
    CHECK_MESSAGE(k->status != check::EquivStatus::Equivalent, k->detail);
}

TEST_CASE("the same function is proven where one version's run learns a parameter is a string") {
    const char* src =
        "export function r5(rank) { return rank || 'x'; }\n"
        "export function r9(rank) { return rank ? rank : 'x'; }\n";
    auto rep = check::proveSourceEquiv(src, src);
    for (const char* n : {"r5", "r9"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE((f->status == check::EquivStatus::Equivalent || f->status == check::EquivStatus::Bounded), n, ": ",
                      f->detail);
    }
    const char* other =
        "export function r5(rank) { return rank || 'y'; }\n"
        "export function r9(rank) { return rank ? 'x' : rank; }\n";
    auto rep2 = check::proveSourceEquiv(src, other);
    for (const char* n : {"r5", "r9"}) {
        const auto* f = equivOf(rep2, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
    }
}

TEST_CASE("a field of an object a closure's maker holds is read as a parameter's, never set") {
    const char* oldSrc =
        "export function make(D) {\n"
        "  function s1(x) { return D.t + x; }\n"
        "  function s2(x) { const a = D.u; return a * 2; }\n"
        "  function s3(x) { return D.t === undefined ? 0 : 1; }\n"
        "  function d1(x) { return D.t + x; }\n"
        "  function d2(o) { o.t = 5; return D.t; }\n"
        "  function d3(x) { return D.t; }\n"
        "  function d4(x) { const a = D.t; host.f(D); return a; }\n"
        "  function d5(x) { D.t = x; return 1; }\n"
        "  return { s1, s2, s3, d1, d2, d3, d4, d5 };\n"
        "}\n"
        "export function install(g) { const A = ['a', 'b']; g.f = (s) => { let n = 0; for (let i = 0; i < A.length; i++) n += s[i]; return n; }; }\n";
    const char* newSrc =
        "export function make(D) {\n"
        "  function s1(x) { return x + D.t; }\n"
        "  function s2(x) { return D.u + D.u; }\n"
        "  function s3(x) { return D.t !== undefined ? 1 : 0; }\n"
        "  function d1(x) { return D.t + x + 1; }\n"
        "  function d2(o) { const r = D.t; o.t = 5; return r; }\n"
        "  function d3(x) { return D ? D.t : 0; }\n"
        "  function d4(x) { host.f(D); return D.t; }\n"
        "  function d5(x) { D.t = x + 1; return 1; }\n"
        "  return { s1, s2, s3, d1, d2, d3, d4, d5 };\n"
        "}\n"
        "export function install(g) { const A = ['a', 'b', 'c']; g.f = (s) => { let n = 0; for (let i = 0; i < A.length; i++) n += s[i]; return n; }; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"s1", "s2", "s3"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3", "d4", "d5", "make", "install"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a function handing on a closure is compared in what the closure's scopes hold") {
    const char* oldSrc =
        "export function mk(x) { const k = 1; return () => k; }\n"
        "export function mk2(x) { const k = x + 1; const f = () => k; return f; }\n"
        "export function mk3(x) { const o = { t: 1 }; return { get: () => o.t }; }\n"
        "export function mk4(x) { let k = 1; const f = () => k; k = x; return f; }\n"
        "export function same(x) { const k = x + 1; return () => k; }\n"
        "export const api = (function () { const D = 5; function rd() { return D; } return { rd }; })();\n";
    const char* newSrc =
        "export function mk(x) { const k = 2; return () => k; }\n"
        "export function mk2(x) { const k = x + 2; const f = () => k; return f; }\n"
        "export function mk3(x) { const o = { t: 2 }; return { get: () => o.t }; }\n"
        "export function mk4(x) { let k = 1; const f = () => k; k = x + 1; return f; }\n"
        "export function same(x) { const k = 1 + x; return () => k; }\n"
        "export const api = (function () { const D = 6; function rd() { return D; } return { rd }; })();\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"mk", "mk2", "mk3", "mk4"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    const auto* s = equivOf(rep, "same");
    REQUIRE(s);
    CHECK_MESSAGE(s->status == check::EquivStatus::Equivalent, s->detail);
}

TEST_CASE("a field compared with undefined or null may be missing or null") {
    const char* oldSrc =
        "export function d1(name, opts) {\n"
        "    const volume = opts.depth !== undefined;\n"
        "    if (volume && opts.layers !== undefined) throw new TypeError('both');\n"
        "    host.f(name, opts.width | 0);\n"
        "    return 1;\n"
        "}\n"
        "export function d2(o) { return o.k == null ? 1 : 2; }\n"
        "export function d3(o) { return o.k ?? 5; }\n"
        "export function d4(o) { if (o.p === undefined) return 0; return 1; }\n"
        "export function s1(o) { return o.k === undefined ? 1 : 2; }\n";
    const char* newSrc =
        "export function d1(name, opts) {\n"
        "    const volume = opts.depth !== undefined;\n"
        "    if (volume && opts.layers !== undefined) throw new TypeError('both');\n"
        "    host.f(name, opts.width | 0, 7);\n"
        "    return 1;\n"
        "}\n"
        "export function d2(o) { return 2; }\n"
        "export function d3(o) { return o.k; }\n"
        "export function d4(o) { return o.p.q === undefined ? 0 : 1; }\n"   // throws where o.p is missing
        "export function s1(o) { return o.k !== undefined ? 2 : 1; }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"d1", "d2", "d3", "d4"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    const auto* s1 = equivOf(rep, "s1");
    REQUIRE(s1);
    CHECK_MESSAGE(s1->status == check::EquivStatus::Equivalent, s1->detail);
}

TEST_CASE("a parameter or a field of one compared with a string may be that string") {
    const char* oldSrc =
        "export function d1(o) { const t = o.type; return t === 'p3' ? host.x(o) : host.y(o); }\n"
        "export function d2(o) { return o.type === 'p3' ? 1 : 2; }\n"
        "export function d3(o) { return o === 'p3' ? 1 : 2; }\n"
        "export function d4(o) { const t = o.type; return t == 'p3' ? 1 : 2; }\n"
        "export function d5(o) { return o !== 'a' ? 1 : 2; }\n"
        "export function s1(o) { return o.type === 'a' ? 1 : 2; }\n"
        "export function s2(o) { return o === 'a' || o === 'b' ? 1 : 2; }\n"
        "export function s3(o) { return o === 'a' && o === 'b' ? 1 : 2; }\n";
    const char* newSrc =
        "export function d1(o) { const t = o.type; return t === 'p3' || t === 'p' ? host.x(o) : host.y(o); }\n"
        "export function d2(o) { return o.type === 'p3' || o.type === 'p' ? 1 : 2; }\n"
        "export function d3(o) { return o === 'p3' || o === 'p' ? 1 : 2; }\n"
        "export function d4(o) { const t = o.type; return t == 'p3' || t == 'p' ? 1 : 2; }\n"
        "export function d5(o) { return 1; }\n"
        "export function s1(o) { const t = o.type; return t !== 'a' ? 2 : 1; }\n"
        "export function s2(o) { return o === 'b' || o === 'a' ? 1 : 2; }\n"
        "export function s3(o) { return 2; }\n";   // one string at most
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"d1", "d2", "d3", "d4", "d5"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    for (const char* n : {"s1", "s2", "s3"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
}

TEST_CASE("a function a call outside reaches is compared as that function") {
    const char* oldSrc =
        "(function () {\n"
        "    const wl = {};\n"
        "    wl.f = function f(x) { return x + 1; };\n"
        "    globalThis.g = function g(x) { host.h(x); return x; };\n"
        "    globalThis.k = function k(x) { wl.q = function q() { return 1; }; host.h(x); return x; };\n"
        "    bro.vision = wl;\n"
        "})();\n";
    const char* newSrc =
        "(function () {\n"
        "    const wl = {};\n"
        "    wl.f = function f(x) { return x + 2; };\n"
        "    globalThis.g = function g(x) { host.h(x); return x; };\n"
        "    globalThis.k = function k(x) { wl.q = function q() { return 2; }; host.h(x); return x; };\n"
        "    bro.vision = wl;\n"
        "})();\n";
    const char* sameSrc =
        "(function () {\n"
        "    const wl = {};\n"
        "    wl.f = function f(x) { return x + 1; };\n"
        "    globalThis.g = function g(x) { const y = x; host.h(y); return y; };\n"
        "    globalThis.k = function k(x) { wl.q = function q() { return 1; }; host.h(x); return x; };\n"
        "    bro.vision = wl;\n"
        "})();\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"g", "k"}) {   // host.h reaches the changed f (and q)
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    auto same = check::proveSourceEquiv(sameSrc, oldSrc);
    const auto* g = equivOf(same, "g");
    REQUIRE(g);
    CHECK_MESSAGE(g->status == check::EquivStatus::Equivalent, g->detail);
}

TEST_CASE("a field set, deleted or read at an index, or a method called, of a call outside's result is outside") {
    const char* oldSrc =
        "const mod = { n: 1 };\n"
        "export function s1(x) { const r = host.f(x); return r.slice(1); }\n"
        "export function s2(x) { const r = host.f(x); r.w = x * 2; return 1; }\n"
        "export function s3(x) { const r = host.f(x); delete r.w; return 2; }\n"
        "export function s4(x) { const r = host.f(x); return Array.isArray(r) ? r[0] : r; }\n"
        "export function d1(x) { const r = host.f(x); r.w = x * 1; host.g(); return 1; }\n"
        "export function d2(x) { const r = host.f(x); r.w = 1; return 1; }\n"
        "export function d3(x) { const r = host.f(x); r.o = mod; return 1; }\n"
        "export function d4(x) { const r = host.f(x); const v = r[0]; host.g(); return v; }\n"
        "export function d5(x) { const r = x > 0 ? host.f(x) : mod; r.w = 3; return mod.w; }\n"
        "export function d6(x) { const r = host.f(x); return r.slice(1); }\n";
    const char* newSrc =
        "const mod = { n: 1 };\n"
        "export function s1(x) { const r = host.f(x); const t = r.slice(1); return t; }\n"
        "export function s2(x) { const r = host.f(x); r.w = x + x; return 1; }\n"
        "export function s3(x) { const r = host.f(x); delete r.w; return 2; }\n"
        "export function s4(x) { const r = host.f(x); if (Array.isArray(r)) return r[0]; return r; }\n"
        "export function d1(x) { const r = host.f(x); host.g(); r.w = x * 1; return 1; }\n"   // order
        "export function d2(x) { const r = host.f(x); return 1; }\n"                          // r.w = 1 throws for null
        "export function d3(x) { const r = host.f(x); r.o = { n: 1 }; return 1; }\n"           // another object
        "export function d4(x) { const r = host.f(x); host.g(); return r[0]; }\n"
        "export function d5(x) { const r = x > 0 ? host.f(x) : mod; r.w = 3; return undefined; }\n"  // mod.w is 3 at x <= 0
        "export function d6(x) { const r = host.f(x); return r.slice(2); }\n";
    auto rep = check::proveSourceEquiv(oldSrc, newSrc);
    for (const char* n : {"s1", "s2", "s3", "s4"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3", "d4", "d5", "d6"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("a builtin given a call outside's result reads it when it is called, and may throw") {
    auto rep = check::proveSourceEquiv(
        "export function s1(x) { const r = host.f(x); return Math.floor(r) + 1; }\n"
        "export function s2(x) { return host.g(host.f(x)); }\n"
        "export function s3(x) { const a = Array.from(host.f(x)); return host.h(a); }\n"
        "export function s4(x) { const r = host.f(x); return Math.floor(r) * 2; }\n"
        "export function d1(x) { const r = host.f(x); const t = r + 1; host.g(); return t; }\n"
        "export function d2(x) { const r = host.f(x); return Math.random(r) === Math.random(r); }\n"
        "export function d3(x) { const r = host.f(x); return Array.from(r) === Array.from(r); }\n"
        "export function d4(x) { const r = host.f(x); Math.floor(r); return 1; }\n"
        "export function d5(x) { const r = host.f(x); const c = r < 1; return 1; }\n"
        "export function d6(x) { const r = host.f(x); const v = r.v; host.g(); return v; }\n"
        "export function d7(x) { const r = host.f(x); const t = r | 0; host.g(); return t; }\n"
        "export function d8(x) { const r = host.f(x); return r < 1 ? 0 : 1; }\n"
        "export function d9(x) { const r = host.f(x); const v = r.v; return 1; }\n"
        "export function d10(x) { const r = host.f(x); const e = r == 1; return 1; }\n"
        "export function s5(x) { const r = host.f(x); return (r | 0) + 0; }\n",
        "export function s1(x) { const r = host.f(x); const f = Math.floor(r); return 1 + f; }\n"
        "export function s2(x) { const r = host.f(x); return host.g(r); }\n"
        "export function s3(x) { return host.h(Array.from(host.f(x))); }\n"
        "export function s4(x) { const r = host.f(x); const n = Math.floor(r); return n + n; }\n"
        "export function d1(x) { const r = host.f(x); host.g(); return r + 1; }\n"       // valueOf after g
        "export function d2(x) { const r = host.f(x); return true; }\n"                    // random
        "export function d3(x) { const r = host.f(x); return true; }\n"                    // two arrays
        "export function d4(x) { const r = host.f(x); return 1; }\n"                       // floor throws for a Symbol
        "export function d5(x) { const r = host.f(x); return 1; }\n"                       // so does <
        "export function d6(x) { const r = host.f(x); host.g(); return r.v; }\n"
        "export function d7(x) { const r = host.f(x); host.g(); return r | 0; }\n"
        "export function d8(x) { const r = host.f(x); return r >= 1 ? 1 : 0; }\n"         // NaN
        "export function d9(x) { const r = host.f(x); return 1; }\n"                       // r.v throws for null
        "export function d10(x) { const r = host.f(x); return 1; }\n"                      // valueOf may throw
        "export function s5(x) { const r = host.f(x); return r >> 0; }\n");                // one int32
    for (const char* n : {"s1", "s2", "s3", "s4", "s5"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3", "d4", "d5", "d6", "d7", "d8", "d9", "d10"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
}

TEST_CASE("what a function leaves in an object the module made is compared") {
    auto rep = check::proveSourceEquiv(
        "export const st = { a: 0, b: 0 };\n"
        "function chk(x) { if (x > 5) throw 1; return x; }\n"
        "export function q1(x) { st.b = 1; return x; }\n"
        "export function q3(x) { st.b = 1; if (x > 5) throw 1; return x; }\n"
        "export function w(x) { st.a = 1; chk(x); st.a = 2; return 0; }\n"
        "export function same(x) { st.b = x + 1; return x; }\n",
        "export const st = { a: 0, b: 0 };\n"
        "function chk(x) { if (x > 5) throw 1; return x; }\n"
        "export function q1(x) { st.b = 2; return x; }\n"
        "export function q3(x) { if (x > 5) throw 1; st.b = 1; return x; }\n"
        "export function w(x) { st.a = 3; chk(x); st.a = 2; return 0; }\n"
        "export function same(x) { st.b = 1 + x; return x; }\n");
    // w: where chk throws, st.a is 1 in one and 3 in the other; what runs
    // after the call on the paths that did not throw does not hide it.
    for (const char* n : {"q1", "q3", "w"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Counterexample, n, ": ", f->detail);
    }
    const auto* same = equivOf(rep, "same");
    REQUIRE(same);
    CHECK_MESSAGE(same->status == check::EquivStatus::Equivalent, same->detail);

    // Made in another order: which object is which is not known.
    auto swapped = check::proveSourceEquiv(
        "export const a = { v: 0 };\nexport const b = { v: 0 };\nexport function f() { a.v = 1; return 0; }\n",
        "export const b = { v: 0 };\nexport const a = { v: 0 };\nexport function f() { a.v = 1; return 0; }\n");
    const auto* f = equivOf(swapped, "f");
    REQUIRE(f);
    CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, f->detail);

    // A function's own object is not one the module made, however many
    // each version's init made.
    auto more = check::proveSourceEquiv(
        "export const a = { v: 0 };\nexport function f(x) { const d = { v: x }; d.v = x + 1; return d.v; }\n",
        "export const a = { v: 0 };\nexport const b = { v: 0 };\nexport const c = { v: 0 };\n"
        "export function f(x) { const d = { v: x }; d.v = 1 + x; return d.v; }\n");
    const auto* m = equivOf(more, "f");
    REQUIRE(m);
    CHECK_MESSAGE(m->status == check::EquivStatus::Equivalent, m->detail);
}

TEST_CASE("what a function does before it throws is compared") {
    auto rep = check::proveSourceEquiv(
        "export function w(o, t) { if (t < 0) { o.x = 1; throw 0; } return t; }\n"
        "export function l(o, t) { if (t < 0) { host.log(1); throw 0; } return t; }\n"
        "export function s(o, t) { if (t < 0) { o.x = 1; throw 0; } return t; }\n",
        "export function w(o, t) { if (t < 0) { o.x = 2; throw 0; } return t; }\n"
        "export function l(o, t) { if (t < 0) { host.log(2); throw 0; } return t; }\n"
        "export function s(o, t) { if (t < 0) { o.x = 1; throw 1; } return t; }\n");
    const auto* w = equivOf(rep, "w");
    REQUIRE(w);
    CHECK_MESSAGE(w->status == check::EquivStatus::Counterexample, w->detail);
    const auto* l = equivOf(rep, "l");
    REQUIRE(l);
    CHECK_MESSAGE(l->status != check::EquivStatus::Equivalent, l->detail);
    const auto* s = equivOf(rep, "s");
    REQUIRE(s);
    CHECK_MESSAGE(s->status == check::EquivStatus::Equivalent, s->detail);
}

TEST_CASE("a long string reaching + by any route is never added as a number") {
    const std::string longLit(72, 'c');
    const std::string pre = "`f(${p})` + '" + longLit + "'";
    auto src = [&](const char* tail) {
        return "function mk(p) { return " + pre + "; }\n"
               "export function viaCall(p) { return mk(p) + '" + tail + "'; }\n"
               "export function viaClosure(p) { let s = " + pre + "; const f = () => s + '" + tail + "'; return f(); }\n"
               "export function viaField(p) { const o = { s: " + pre + " }; return o.s + '" + tail + "'; }\n"
               "export function viaArray(p) { const a = [" + pre + "]; return a[0] + '" + tail + "'; }\n"
               "export function viaMul(p) { return (" + pre + ") + p * p; }\n";
    };
    auto rep = check::proveSourceEquiv(src("b"), src("c"));
    for (const char* n : {"viaCall", "viaClosure", "viaField", "viaArray"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status != check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK_MESSAGE(f->status != check::EquivStatus::Bounded, n, ": ", f->detail);
    }
    // The same function both sides: a string plus a product is not compared
    // over doubles.
    auto same = check::proveSourceEquiv(src("b"), src("b"));
    const auto* m = equivOf(same, "viaMul");
    REQUIRE(m);
    CHECK(!m->floatValues);
}

TEST_CASE("integers that may pass 2^53 are compared as the doubles JS computes") {
    auto rep = check::proveSourceEquiv(
        "function lenSq(x, y) { return x * x + y * y; }\n"
        "function dot(o) { return o.x * o.x + o.y * o.y; }\n"
        "function off(x) { return x * x + 1; }\n"
        "function assoc(a, b, c) { return (a * a + b * b) + c * c; }\n",
        "function lenSq(x, y) { return y * y + x * x; }\n"
        "function dot(o) { const x = o.x, y = o.y; return y * y + x * x; }\n"
        "function off(x) { return x * x; }\n"
        "function assoc(a, b, c) { return a * a + (b * b + c * c); }\n");
    for (const char* n : {"lenSq", "dot"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
        CHECK(f->detail.find("as doubles") != std::string::npos);
    }
    const auto* off = equivOf(rep, "off");
    REQUIRE(off);
    CHECK(off->status == check::EquivStatus::Counterexample);
    CHECK(off->floatValues);
    // Sums past 2^53 round: the order they are added in is seen.
    const auto* assoc = equivOf(rep, "assoc");
    REQUIRE(assoc);
    CHECK(assoc->status == check::EquivStatus::Counterexample);
}

TEST_CASE("prove: a class's method, with its other methods in view") {
    check::ProveOptions opts;
    opts.method = "area";
    opts.synthesizeTests = false;
    opts.equivalentToSource =
        "class R { w() { return this.b - this.a; } area() { const k = this.w(); return k + k + k; } }";
    auto same = check::proveJsFunction(
        "class { w() { return this.b - this.a; } area() { return this.w() * 3; } }", opts);
    CHECK_MESSAGE(same.error.empty(), same.error);
    CHECK_MESSAGE(same.equivalent, same.equivalenceDetail);
    opts.equivalentToSource =
        "class R { w() { return this.b - this.a; } area() { const k = this.w(); return k * k; } }";
    auto sq = check::proveJsFunction(
        "class { w() { return this.b - this.a; } area() { return this.w() * this.w(); } }", opts);
    CHECK_MESSAGE(sq.equivalent, sq.equivalenceDetail);

    opts.equivalentToSource =
        "class R { w() { return this.a - this.b; } area() { const k = this.w(); return k + k + k; } }";
    auto diff = check::proveJsFunction(
        "class { w() { return this.b - this.a; } area() { return this.w() * 3; } }", opts);
    CHECK(!diff.equivalent);
    CHECK(diff.hasCounterexample);

    check::ProveOptions notClass;
    notClass.method = "area";
    CHECK(!check::proveJsFunction("function area() { return 1; }", notClass).error.empty());
    check::ProveOptions missing;
    missing.method = "nope";
    missing.synthesizeTests = false;
    auto none = check::proveJsFunction("class { area() { return 1; } }", missing);
    CHECK(none.error.find("no method of that name") != std::string::npos);
    CHECK(!none.verified);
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
