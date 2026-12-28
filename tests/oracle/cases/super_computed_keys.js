// super[k] with every kind of key and receiver.
"use strict";
const lib = (h) => ({ __proto__: h, w(k, v) { super[k] = v; }, wa(v) { super.a = v; } });
const t = (f) => { try { return String(f()); } catch (e) { return e.name; } };
class B { static k() {} } class D extends B {}
const rs = { plain: {}, arr: [1, , 3], arr2: [1, 2.5, "x"], fn: function f(p) {}, D, Dp: D.prototype, inst: new D, f64: new Float64Array(3), map: new Map, str: Object("ste"), arg: (function () { return arguments; })(1, 2), date: new Date(5), px: new Proxy({}, {}), nul: Object.create(null), num: Object(5), re: /a/, prom: Promise.resolve() };
for (const [hn, h] of [["plain", {}], ["null", null], ["arr", [1]], ["fn", D], ["f64", new Float64Array(3)], ["str", Object("ste")], ["px", new Proxy({}, {})], ["map", new Map]])
  for (const n in rs) {
    let s = hn + " " + n + ":"; const l = lib(h);
    for (const k of [1.5, 2, 7, 1, "zz", "4294967295", Symbol.iterator, true]) { s += " " + t(() => (l.w.call(rs[n], k, "v"), rs[n][k])).slice(0, 60); Reflect.deleteProperty(rs[n], k); }
    s += " " + t(() => (l.wa.call(rs[n], 5), rs[n].a)); delete rs[n].a;
    console.log(s);
  }
// reads through super, every key kind
class P { get 1() { return "g1" + (this === q); } get "1.5"() { return "g1.5"; } get true() { return "gt"; } get null() { return "gn"; } "undefined"() {} static 3 = 4; get NaN() { return 1; } get "0"() { return "z"; } get 7() { return "seven"; } }
const q = { __proto__: P.prototype, r(k) { return super[k]; }, c(k) { return super[k](1); } };
for (const k of [1, 1.5, true, null, undefined, NaN, -0, 7n, "7", { toString() { return "1"; } }, 99, Symbol.iterator, 2n]) console.log(String(typeof k === "symbol" ? "sy" : k), t(() => q.r(k)), t(() => q.c(k)));
const mk = (p) => ({ __proto__: p, r(k) { return super[k]; }, l() { return super.length; } });
for (const p of [[5, 6, 7], "ab".split(""), Object("xyz"), new Uint8Array([9, 8]), P, new Map([[1, 2]]), (function () { return arguments; })(3, 4), new Proxy([1, 2], {}), null, function (a, b) {}])
  { const m = mk(p); console.log(t(() => [m.r(0), m.r("1"), m.r(1.5), m.r(3), m.r(true), m.r("length"), m.r(-1), m.r(1n)].join()), t(() => m.l())); }
