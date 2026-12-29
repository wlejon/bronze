// Every way a property on a chain changes, seen through sites already warm.
const out = (...a) => console.log(a.map((x) => typeof x === "string" ? x : JSON.stringify(x) ?? String(x)).join(" "));
const tryIt = (f) => { try { return f(); } catch (e) { return e.constructor.name; } };
const kinds = {
  plain: () => ({ v: 1, f() { return 1; }, z: 0 }), dict: () => { const o = { v: 1, q: 0, f() { return 1; }, z: 0 }; delete o.q; return o; }, sealed: () => Object.seal({ v: 1, f() { return 1; }, z: 0 }),
  noext: () => Object.preventExtensions({ v: 1, f() { return 1; }, z: 0 }), cls: () => { class A { static v = 1; static f() { return 1; } } A.z = 0; return A; },
  func: () => { function A() {} A.v = 1; A.f = () => 1; A.z = 0; return A; }, big: () => { const o = { v: 1, f() { return 1; }, z: 0 }; for (let i = 0; i < 1200; i++) o["k" + i] = i; return o; },
  date: () => Object.assign(new Date(0), { v: 1, f() { return 1; }, z: 0 }), arr: () => Object.assign([1], { v: 1, f() { return 1; }, z: 0 }), map: () => Object.assign(new Map(), { v: 1, f() { return 1; }, z: 0 }),
  nul: () => Object.assign(Object.create(null), { v: 1, f() { return 1; }, z: 0 }), sealedDict: () => { const o = { v: 1, q: 0, f() { return 1; }, z: 0 }; delete o.q; return Object.seal(o); },
};
const steps = {
  store: (P) => { P.v = 2; P.f = () => 2; }, storek: (P) => { for (const k of ["v", "f"]) P[k] = k === "v" ? 2 : () => 2; }, reflect: (P) => { Reflect.set(P, "v", 2); Reflect.set(P, "f", () => 2); }, assign: (P) => Object.assign(P, { v: 2, f: () => 2 }),
  value: (P) => { Object.defineProperty(P, "v", { value: 2 }); Object.defineProperty(P, "f", { value: () => 2 }); }, ro: (P) => { Object.defineProperty(P, "v", { writable: false }); Object.defineProperty(P, "f", { value: () => 2, writable: false }); },
  getter: (P) => { Object.defineProperty(P, "v", { get() { return "g"; }, configurable: true }); Object.defineProperty(P, "f", { get() { return () => "gf"; }, configurable: true }); },
  pair: (P) => { Object.defineProperty(P, "v", { get() { return "g"; }, set(x) { log.push("set" + x); }, configurable: true }); }, pair2: (P) => { Object.defineProperty(P, "v", { get() { return "g2"; }, configurable: true }); },
  toData: (P) => { Object.defineProperty(P, "v", { value: "d", writable: true, configurable: true }); }, del: (P) => { delete P.v; delete P.f; }, readd: (P) => { P.v = 3; P.f = () => 3; }, freeze: (P) => Object.freeze(P), other: (P) => { P.n1 = 1; delete P.n1; },
  up: (P) => Object.setPrototypeOf(P, { v: "up", f: () => "up" }), upRo: (P) => { delete P.v; Object.setPrototypeOf(P, Object.freeze({ v: "ro", f: () => "ro" })); }, hidden: (P) => { Object.defineProperty(P, "v", { enumerable: false }); }, dget: (P) => { P.__defineGetter__?.("v", () => "dg"); },
};
const log = [];
const orders = [["store", "ro", "store"], ["getter", "pair", "pair2", "toData", "store"], ["del", "readd", "freeze", "store"], ["other", "storek", "value", "del", "up"], ["up", "del", "readd", "upRo"], ["reflect", "assign", "hidden", "ro", "del", "readd"], ["pair", "del", "readd", "dget", "freeze"], ["freeze", "value", "del", "up"], ["ro", "del", "upRo", "readd"]];
for (const kind in kinds) for (const order of orders) {
  const P = kinds[kind](), kid = Object.create(P), far = Object.create(kid), fkid = typeof P === "function" ? class extends P {} : kid;
  const rv = (o) => o.v, rk = (o, k) => o[k], cf = (o) => o.f(), ck = (o, k) => o[k](), ha = (o) => "v" in o, wr = (o) => { "use strict"; const n = Object.create(o); n.v = 9; return [Object.hasOwn(n, "v"), n.v]; }, rn = (o) => o.n1, kv = (o) => Object.keys(o).length, fi = (o) => { let s = ""; for (const k in o) if (k.length < 2) s += k; return s; };
  const all = () => [P, kid, far, fkid].map((o) => [tryIt(() => rv(o)), tryIt(() => rk(o, "v")), tryIt(() => cf(o)), tryIt(() => ck(o, "f")), ha(o), tryIt(() => wr(o)), rn(o), kv(o), fi(o)].join());
  const warm = () => { let r; for (let i = 0; i < 12; i++) r = all(); return r; };
  const seen = [warm().join("|")];
  for (const s of order) { const done = tryIt(() => { "use strict"; steps[s](P); return "ok"; }); const first = all().join("|"), again = warm().join("|"); seen.push(s + ":" + done, first, first === again ? "=" : again); }
  let h = 0; for (const c of seen.join("\n")) h = (h * 31 + c.charCodeAt(0)) | 0;
  out(kind, order.join(), h, seen.at(-2), log.splice(0).join());
}
