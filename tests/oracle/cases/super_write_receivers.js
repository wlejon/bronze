// A setter that writes its own name through `super`, for a subclass of each
// built-in: the property becomes the receiver's own.
const log = (...a) => console.log(...a.map((x) => typeof x === "string" ? x : JSON.stringify(x) ?? String(x)));
const attempt = (f) => { try { return f(); } catch (e) { return e.constructor.name; } };
const bases = { Object, Array, Map, Set, WeakMap, Date, RegExp, Error, Uint8Array, ArrayBuffer, DataView: class extends DataView { constructor() { super(new ArrayBuffer(8)); } }, Promise: class extends Promise { constructor() { super(() => {}); } }, String, Number, Boolean };
for (const [name, Base] of Object.entries(bases)) {
  class X extends Base {
    get q() { return "getter"; }
    set q(v) { super.q = v; }
    get [7]() { return "g7"; }
    set [7](v) { super[7] = v; }
    set lateData(v) { super.lateData = v + 1; }
  }
  const x = new X();
  for (let i = 0; i < 3; ++i) {
    log(name, attempt(() => { x.q = i; return "ok"; }), attempt(() => Object.getOwnPropertyDescriptor(x, "q")), attempt(() => { x[7] = i; return "ok"; }), attempt(() => Object.getOwnPropertyDescriptor(x, 7)), attempt(() => { x.lateData = i; return x.lateData; }));
  }
  const y = new X(); Object.preventExtensions(y); log(attempt(() => { y.q = 1; return "ok"; }), attempt(() => { "use strict"; y.q = 1; return "ok"; }), Object.hasOwn(y, "q"));
  const f = Object.getOwnPropertyDescriptor(X.prototype, "q").set;
  log(attempt(() => Reflect.set({}, "q", 1, new X())), attempt(() => { const z = new X(); Object.defineProperty(z, "q", { get() { return 1; }, configurable: true }); f.call(z, 5); return z.q; }));
}
class F { static get q() { return 1; } static set q(v) { super.q = v; } } for (let i = 0; i < 2; ++i) { log(attempt(() => { F.q = i; return "ok"; })); log(typeof Object.getOwnPropertyDescriptor(F, "q").get); }
class G extends F {} log(attempt(() => { G.q = 5; return "ok"; })); log(Object.getOwnPropertyDescriptor(G, "q") ?? "none"); F.name2 = 1;
const fn = { __proto__: Function.prototype, s() { super.name = "zz"; super.length = 3; super.prototype = 4; super.other = 5; } }; function ff(a, b) {} log(attempt(() => { "use strict"; fn.s.call(ff); return "ok"; }), ff.name, ff.length, typeof ff.prototype, ff.other);
