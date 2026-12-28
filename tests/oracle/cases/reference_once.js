// What names a property is evaluated once, in the order of ECMA-262 13.15 and 13.3.7, for every target: o[k], super.k, super[k], o.#k, in assignments, updates and patterns. (V8 converts an object key twice in o[k] op= v; 6.2.5.5 GetValue keeps the converted key.)
"use strict";
const log = []; const L = (x, v) => (log.push(x), v); const k = (n) => ({ toString() { log.push("k" + n); return n; } });
const t = (n, f) => { log.length = 0; let r; try { r = JSON.stringify(f()); } catch (e) { r = e.name; } console.log(n, r, log.join()); };
const px = (o, n) => new Proxy(o, { get(t, q, r) { log.push(n + "g" + String(q)); return Reflect.get(t, q, r); }, set(t, q, v, r) { log.push(n + "s" + String(q)); return Reflect.set(t, q, v, r); } });
class A { set x(v) { log.push("set x" + v); this._x = v; } get x() { log.push("get x"); return this._x; } get y() { return 7; } m() { return this.n; } }
class B2 extends A {
  a() { super.x = 1; super.x++; ++super.x; super.x += 2; super.x **= 2; return this._x; }
  b() { super.x = null; const r = [super.x ??= L("rhs", 5), super.x ??= L("rhs2", 6), super.x ||= 8, super.x &&= 9]; return [r, this._x]; }
  c() { const q = k("x"); super[q] = 3; super[q]++; super[q] += 1; super[q] ??= 1; return this._x; }
  d() { [super.x, super[k("z")]] = [1, 2]; ({ a: super.x, b: super["w"] } = { a: 5, b: 6 }); return this; }
  e() { for (super.x of [1, 2]); for (super.q in { p: 1 }); return this; }
  f() { super.y = 1; }
  g() { return super[(Object.setPrototypeOf(B2.prototype, { x: "moved" }), "x")]; }
  h() { this.n = 4; return super.m`x` + (super.m)() + super["m"]?.() ; }
  i() { return [super.nope?.(), super.nope?.z, typeof super.m, super.m.name]; }
  j() { super.x = 2n; return String(super.x++) + String(--super.x) + String(this._x); }
}
for (const m of ["a", "b", "c", "d", "e", "f", "h", "i", "j", "g"]) t(m, () => new B2()[m]());
t("key once", () => { const o = { a: 1 }; o[k("a")]++; o[k("a")] += 1; o[k("a")] ||= 1; --o[k("a")]; o[k("b")] ??= 2; return o; });
t("null base", () => { const o = null; o[k("a")]++; });
t("null base set", () => { const o = undefined; o[L("key", k("a"))] = L("rhs", 1); });
t("order", () => { const o = px({ a: 1 }, "o"); o[k("a")] += L("rhs", 1); return o; });
t("rest", () => { const { [k("a")]: q, ...r } = { a: 1, b: 2 }; return [q, r]; });
t("pattern order", () => { const o = {}; ({ [k("a")]: L("tgt", o)[k("t")] = L("def", 3) } = px({}, "s")); return o; });
t("pattern 2", () => { const o = {}; ({ [L("e1", "a")]: L("tgt", o).z, [L("e2", "b")]: o.y, ...o.r } = { a: 1, b: 2, c: 3 }); return o; });
t("arr pattern", () => { const o = {}; [L("t0", o)[k("p")], ...o.r] = [1, 2, 3]; return o; });
t("spread wrap", () => [{ ...Object("ab") }, { ...Object.assign(Object("cd"), { e: 1 }) }, Object.assign({}, Object("xy"))]);
t("priv", () => { class P { #a = 1; r() { this.#a++; this.#a += 3; this.#a ||= 9; this.#a &&= 10; ({ q: this.#a } = { q: this.#a + 1 }); [this.#a] = [this.#a * 2]; return this.#a--; } } return new P().r(); });
t("num keys", () => { const o = {}; for (let i = 0; i < 4; i++) { o[i / 2] ??= 0; o[i / 2]++; o["k" + i] = i; o["k" + i] *= 2; } return o; });
t("sym", () => { const s = Symbol(), o = { [s]: 1 }; o[s]++; o[{ [Symbol.toPrimitive]: () => s }] += 5; return o[s]; });
t("bigint key", () => { const a = [1, 2]; a[1n]++; a[0n] += 4; return a; });
t("arrow", () => { class C extends A { z() { return (() => { super.x = 1; super.x += 4; return super.x; })(); } } return new C().z(); });
t("static", () => { class P { static v = 1; } class Q extends P { static s() { super.v++; return [Q.v, P.v]; } } return Q.s(); });
t("obj", () => { const o = { __proto__: { v: 1, get w() { return this.v; } }, r() { super.v += 1; super.v++; return [super.v, super.w, this.v]; } }; return o.r(); });
t("del super", () => { class C extends A { z() { delete super.x; } } return new C().z(); });
t("del super key", () => { class C extends A { z() { delete super[L("e", k("x"))]; } } return new C().z(); });
t("del super early", () => { class C extends A { constructor() { delete super[L("no")]; } } return new C(); });
t("early pat", () => { class C extends A { constructor() { [super.x] = [L("r", 1)]; } } return new C(); });
t("early for", () => { class C extends A { constructor() { for (super.x of [1]); } } return new C(); });
t("typeof early", () => { class C extends A { constructor() { typeof super.x; } } return new C(); });
t("new super", () => { class P { static K = class { constructor(v) { this.v = v; } }; } class Q extends P { static z() { return [new super.K(3), new super["K"], new super.K(4).v, super["a", "K"].name]; } } return Q.z(); });
