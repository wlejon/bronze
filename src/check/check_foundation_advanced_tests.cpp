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

namespace {
const check::FunctionEquivResult* equivOf(const check::ProveEquivReport& rep, const std::string& name) {
    for (const auto& f : rep.functions) {
        if (f.name == name) return &f;
    }
    return nullptr;
}
}  // namespace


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
        "export function s2(x) { const r = host.f(x); const g = host.g(r); return g; }\n"
        "export function s3(x) { const r = host.f(x); const a = Array.from(r); const h = host.h(a); return h; }\n"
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
        "export function d11(x) { const a = host.f(x); return host.h(a); }\n"
        "export function s5(x) { const r = host.f(x); return (r | 0) + 0; }\n",
        "export function s1(x) { const r = host.f(x); const f = Math.floor(r); return 1 + f; }\n"
        "export function s2(x) { const r = host.f(x); return host.g(r); }\n"
        "export function s3(x) { const r = host.f(x); const a = Array.from(r); return host.h(a); }\n"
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
        "export function d11(x) { return host.h(host.f(x)); }\n"                          // host.h is read before f
        "export function s5(x) { const r = host.f(x); return r >> 0; }\n");                // one int32
    for (const char* n : {"s1", "s2", "s3", "s4", "s5"}) {
        const auto* f = equivOf(rep, n);
        REQUIRE(f);
        CHECK_MESSAGE(f->status == check::EquivStatus::Equivalent, n, ": ", f->detail);
    }
    for (const char* n : {"d1", "d2", "d3", "d4", "d5", "d6", "d7", "d8", "d9", "d10", "d11"}) {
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

    // 9. Certified named hard constraints in solveJsFunctionExtended (UNSAT proof + SAT replay + non-cert rejection)
    {
        check::SolveOptions uopts;
        uopts.domainMin = -100;
        uopts.domainMax = 100;
        uopts.requireCertifiedProof = true;
        uopts.namedConstraints.push_back({"lo_bound", "(x) => x >= 20"});
        uopts.namedConstraints.push_back({"hi_bound", "(x) => x <= 10"});
        auto unsatRes = check::solveJsFunction("(x) => true", uopts);
        INFO("error=" << unsatRes.error);
        CHECK(unsatRes.status == check::SolveStatus::Unsat);
        CHECK(unsatRes.proofCertified);
        CHECK(!unsatRes.proofCertKind.empty());
        CHECK(unsatRes.proofCertKind != "none");
        CHECK(unsatRes.proofCertKind != "heuristic_unchecked");
        CHECK(!unsatRes.unsatCore.empty());

        check::SolveOptions sopts;
        sopts.domainMin = -100;
        sopts.domainMax = 100;
        sopts.requireCertifiedProof = true;
        sopts.namedConstraints.push_back({"c1", "(x, y) => x + y === 15"});
        sopts.namedConstraints.push_back({"c2", "(x, y) => x > 10 && y > 0"});
        auto satRes = check::solveJsFunction("(x, y) => true", sopts);
        INFO("error=" << satRes.error);
        CHECK(satRes.status == check::SolveStatus::Sat);
        CHECK(satRes.proofCertified);
        CHECK(satRes.proofCertKind == "sat_model_verified");
        REQUIRE(satRes.args.size() == 2);
        CHECK(satRes.args[0] + satRes.args[1] == 15);
        CHECK(satRes.args[0] > 10);
        CHECK(satRes.args[1] > 0);

        // Non-certified extended modes (float ICP, timeoutMs, UF/callback SAT) honestly refuse requireCertifiedProof.
        check::SolveOptions fopts;
        fopts.floatParams = true;
        fopts.requireCertifiedProof = true;
        auto fpRes = check::solveJsFunction("(x) => x > 1.0", fopts);
        CHECK(fpRes.status == check::SolveStatus::Unknown);
        CHECK(!fpRes.proofCertified);

        check::SolveOptions topts;
        topts.domainMin = -10;
        topts.domainMax = 10;
        topts.timeoutMs = 500;
        topts.requireCertifiedProof = true;
        topts.namedConstraints.push_back({"lo", "(x) => x > 5"});
        auto tRes = check::solveJsFunction("(x) => x < 0", topts);
        CHECK(tRes.status == check::SolveStatus::Unknown);
        CHECK(!tRes.proofCertified);

        // UF/callback SAT in named constraints must NEVER be falsely certified via eval_concrete!
        check::SolveOptions ufOpts;
        ufOpts.domainMin = 0;
        ufOpts.domainMax = 10;
        ufOpts.callbackParams.insert("cb");
        ufOpts.requireCertifiedProof = true;
        ufOpts.namedConstraints.push_back({"zero_cb", "(x, cb) => cb(x) === 0"});
        auto ufRes = check::solveJsFunction("(x, cb) => x >= 0", ufOpts);
        CHECK(ufRes.status == check::SolveStatus::Unknown);
        CHECK(!ufRes.proofCertified);

        // Named constraint with a loop exceeding unroll cap must return Unknown (not false Unsat)!
        check::SolveOptions loopOpts;
        loopOpts.domainMin = 0;
        loopOpts.domainMax = 200;
        loopOpts.requireCertifiedProof = true;
        loopOpts.namedConstraints.push_back({
            "big_loop",
            "(n) => { let s = 0; for (let i = 0; i < n; i++) s += 1; return s === 150; }"});
        auto loopRes = check::solveJsFunction("(n) => n >= 0", loopOpts);
        CHECK(loopRes.status == check::SolveStatus::Unknown);
        CHECK(!loopRes.proofCertified);
    }
}

TEST_CASE("Math.round as ceil, a comparison and a step down is its definition on the bits, for every double") {
    // What the backend emits (il_lowering_spec.cpp kRound) against the
    // rounding written on the sign, the exponent and the fraction alone.
    using brass::verify::BVOp;
    using Node = brass::verify::BVNodeId;
    brass::verify::BVContext ctx;
    const Node x = ctx.make_var("x", 64, true);
    const auto k = [&](uint64_t v) { return ctx.make_const(v, 64); };
    const auto two = [&](BVOp op, Node a, Node b) { return ctx.make_binary(op, a, b, 64); };
    const auto is = [&](BVOp op, Node a, Node b) { return ctx.make_binary(op, a, b, 1); };
    const auto pick = [&](Node c, Node a, Node b) { return ctx.make_ite(c, a, b); };

    const Node above = ctx.make_unary(BVOp::FCeil, x, 64);
    const Node emitted = pick(is(BVOp::FGe, x, two(BVOp::FSub, above, k(0x3FE0000000000000ULL))), above,
                              two(BVOp::FSub, above, k(0x3FF0000000000000ULL)));

    const uint64_t sign = uint64_t{1} << 63;
    const Node neg = is(BVOp::Ne, two(BVOp::And, x, k(sign)), k(0));
    const Node mag = two(BVOp::And, x, k(~sign));
    const Node exp = two(BVOp::LShr, mag, k(52));
    const Node mant = two(BVOp::And, x, k(0x000FFFFFFFFFFFFFULL));
    const Node shift = two(BVOp::Sub, k(1075), exp);
    const Node ulp = two(BVOp::Shl, k(1), shift), half = two(BVOp::LShr, ulp, k(1));
    const Node frac = two(BVOp::And, x, two(BVOp::Sub, ulp, k(1)));
    const Node cut = two(BVOp::Sub, x, frac);
    const Node away = pick(neg, is(BVOp::Ugt, frac, half), is(BVOp::Uge, frac, half));
    const Node halfToOne = pick(neg, pick(is(BVOp::Eq, mant, k(0)), k(sign), k(0xBFF0000000000000ULL)),
                                k(0x3FF0000000000000ULL));
    const Node defined = pick(is(BVOp::Uge, exp, k(1075)), x,
                              pick(is(BVOp::Ult, exp, k(1022)), two(BVOp::And, x, k(sign)),
                                   pick(is(BVOp::Eq, exp, k(1022)), halfToOne,
                                        pick(away, two(BVOp::Add, cut, ulp), cut))));

    const Node number = is(BVOp::Ule, mag, k(0x7FF0000000000000ULL));
    const auto differs = [&](Node of) { return ctx.make_binary(BVOp::And, number, is(BVOp::Ne, of, defined), 1); };
    CHECK(brass::verify::solve_nonzero(ctx, differs(emitted), 1000000).status == brass::verify::SolveOutcome::Unsat);
    // floor(x + 0.5), the tempting one, is not it (0.49999999999999994).
    const Node naive = ctx.make_unary(BVOp::FFloor, two(BVOp::FAdd, x, k(0x3FE0000000000000ULL)), 64);
    CHECK(brass::verify::solve_nonzero(ctx, differs(naive)).status == brass::verify::SolveOutcome::Sat);
}
