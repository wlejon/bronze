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
