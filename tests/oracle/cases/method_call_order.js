// Method calls: what is called, on what, in which order, and when a cached
// answer must stop being one.
const log = (...a) => console.log(JSON.stringify(a));
const tryIt = (f) => { try { return f(); } catch (e) { return e.constructor.name; } };

// The function is read before the arguments are evaluated (13.3.6.1).
{
  const ev = [];
  const o = { get m() { ev.push("get"); return (...a) => { ev.push("call"); return a.length; }; } };
  function go(o) { return o.m(ev.push("a"), ev.push("b")); }
  for (let i = 0; i < 3; i++) go(o);
  log("getter order", ev);
}
{
  function go(o) { return o.m((o.m = () => "new", 1)); }
  const r = [];
  for (let i = 0; i < 4; i++) r.push(go({ m() { return "old"; } }));
  log("argument replaces own", r);
}
{
  class A { m() { return "old"; } }
  function go(o, f) { return o.m(f()); }
  const a = new A(), r = [];
  r.push(go(a, () => 0), go(a, () => 0));
  r.push(go(a, () => { A.prototype.m = () => "new"; }));
  r.push(go(a, () => 0));
  r.push(go(a, () => { a.m = () => "own"; }));
  r.push(go(a, () => 0));
  r.push(go(a, () => { delete a.m; delete A.prototype.m; }));
  r.push(tryIt(() => go(a, () => 0)));
  log("argument replaces inherited", r);
}
{
  const ev = [];
  function go(o) { return o.m(ev.push("arg")); }
  for (const o of [{}, { m: 1 }, { m: {} }, null, undefined, 5, "s", [], () => 0]) ev.push(tryIt(() => go(o)));
  log("not callable, after arguments", ev);
}
{
  const ev = [];
  function go(o, k) { return o[k()](ev.push("arg")); }
  ev.push(tryIt(() => go(null, () => { ev.push("key"); return "x"; })));
  ev.push(tryIt(() => go({}, () => { ev.push("key"); return { toString() { ev.push("str"); return "q"; } }; })));
  log("computed order", ev);
}
// A subclass of each built-in whose method is patched after it was called.
{
  const bases = {
    DataView: () => class extends DataView { constructor() { super(new ArrayBuffer(8)); } },
    Uint8Array: () => class extends Uint8Array { constructor() { super(8); } },
    RegExp: () => class extends RegExp { constructor() { super("a"); } },
    Array: () => class extends Array {},
    Map: () => class extends Map {},
    Date: () => class extends Date { constructor() { super(0); } },
  };
  const use = {
    DataView: (o) => o.getInt8(0), Uint8Array: (o) => o.indexOf(0), RegExp: (o) => o.test("a"),
    Array: (o) => o.indexOf(0), Map: (o) => o.has(0), Date: (o) => o.getTime(),
  };
  const name = { DataView: "getInt8", Uint8Array: "indexOf", RegExp: "test", Array: "indexOf", Map: "has", Date: "getTime" };
  for (const k in bases) {
    const C = bases[k](), o = new C(), r = [];
    for (let i = 0; i < 5; i++) r.push(use[k](o));
    C.prototype[name[k]] = () => "patched";
    r.push(use[k](o), use[k](o));
    Object.defineProperty(C.prototype, name[k], { get() { return () => "getter"; }, configurable: true });
    r.push(use[k](o));
    o[name[k]] = () => "own";
    r.push(tryIt(() => use[k](o)));
    delete C.prototype[name[k]];
    r.push(use[k](o));
    Object.defineProperty(o, name[k], { value: () => "own2", configurable: true, writable: true });
    r.push(use[k](o));
    delete o[name[k]];
    r.push(use[k](o));
    Object.setPrototypeOf(o, { [name[k]]: () => "other" });
    r.push(use[k](o));
    log(k, r);
  }
}
// Statics, inherited statics, and the functions' own call/apply/bind.
{
  class A { static s() { return ["A", this.name]; } }
  class B extends A {}
  class C extends B {}
  function go(F) { return F.s(); }
  const r = [];
  for (let i = 0; i < 3; i++) r.push(go(A), go(B), go(C));
  B.s = () => "B"; r.push(go(A), go(B), go(C));
  delete B.s; r.push(go(B), go(C));
  Object.setPrototypeOf(C, { s() { return "elsewhere"; } }); r.push(go(C));
  A.s = 5; r.push(tryIt(() => go(A)), tryIt(() => go(B)));
  log("statics", r);
}
{
  function f() { return "f"; }
  function go(f) { return f.call(null); }
  const r = [go(f), go(f), go(f)];
  f.call = () => "own"; r.push(go(f));
  delete f.call; r.push(go(f));
  Object.setPrototypeOf(f, { call() { return "proto"; } }); r.push(go(f));
  const g = () => "g"; r.push(go(g), go(g));
  Object.setPrototypeOf(g, null); r.push(tryIt(() => go(g)));
  log("call", r);
}
// Primitive receivers keep `this` as they are in strict code.
{
  const o = { strict: function () { "use strict"; return typeof this; }, m() { return this === o; } };
  log("this", o.strict(), o["strict"](), (0, o.strict)(), (o.m)(), o?.m(), o.m?.(), o.no?.(tryIt(() => log("never"))));
}
{
  const r = [];
  function go(v) { return v.toString(); }
  for (const v of [1, "s", true, Symbol("q"), 10n, 1.5, "t", null, undefined, [1, 2], () => 1, NaN, -0]) r.push(tryIt(() => go(v)));
  for (const v of [1, "s", 1, "s", true]) r.push(go(v));
  log("primitives", r);
}
// One site, many shapes; functions with fewer and more parameters.
{
  const make = (i) => { const o = {}; for (let j = 0; j < i; j++) o["p" + j] = j; return Object.setPrototypeOf(o, { m(a, b = "d", ...c) { return [i, a, b, c.length, arguments.length]; } }); };
  const os = Array.from({ length: 12 }, (_, i) => make(i));
  function go0(o) { return o.m(); } function go4(o) { return o.m(1, 2, 3, 4); } function gos(o, a) { return o.m(...a); }
  const r = [];
  for (let n = 0; n < 3; n++) for (const o of os) r.push(go0(o).join(), go4(o).join(), gos(o, [1, , 3]).join());
  log("many", r.length, new Set(r).size, r.slice(-6));
}
// Spread: the function first, then the iteration.
{
  const ev = [];
  const o = { get m() { ev.push("get"); return (...a) => a.length; } };
  const it = { *[Symbol.iterator]() { ev.push("iter"); yield 1; yield 2; } };
  function go(o) { return o.m(0, ...it, ev.push("last")); }
  ev.push(go(o), go(o));
  ev.push(tryIt(() => ({}).m(...it)), tryIt(() => null.m(...it)));
  log("spread", ev);
}
// Class constructors, bound functions, proxies, dictionaries, accessors.
{
  class K {}
  const bound = function () { return this.v; }.bind({ v: "b" });
  const p = new Proxy({}, { get(t, k, r) { return function () { return [k, this === r]; }; } });
  const d = { a: 1, m() { return this.a; } }; delete d.a; d.a = 7;
  function go(o) { return o.m(); }
  const r = [];
  for (let i = 0; i < 3; i++) r.push(tryIt(() => go({ m: K })), go({ m: bound }), go(p), go(d), go({ m: new Proxy(() => "px", {}) }));
  d.m = () => "n"; r.push(go(d));
  log("kinds", r);
}
// new.target inside a method called while constructing is undefined.
{
  const o = { m() { return new.target; } };
  function F() { this.r = o.m() === undefined; this.t = new.target === F; }
  const r = []; for (let i = 0; i < 3; i++) r.push(new F());
  log("new.target", r);
}
// A chain change in the middle, with the site warm.
{
  const a = { m: () => "a" }, b = Object.create(a), c = Object.create(b), d = Object.create(c);
  function go(o) { return o.m(); }
  const r = [go(d), go(d), go(d)];
  c.m = () => "c"; r.push(go(d)); delete c.m; r.push(go(d));
  Object.setPrototypeOf(b, { m: () => "z" }); r.push(go(d));
  Object.defineProperty(b, "m", { get() { return () => this === d; } }); r.push(go(d), go(d));
  log("chain", r);
}
