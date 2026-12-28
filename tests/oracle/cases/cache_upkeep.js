// What a cache keeps must fall when the object it speaks of changes.
const out = (...a) => console.log(a.map(String).join(" "));
function sealedLate(seal) {
  const P = seal({ m() { return "a"; }, n: 1 });
  function set(o, f) { o.m = f; } function setk(o, k, f) { o[k] = f; }
  for (let i = 0; i < 50; i++) { set(P, () => "b"); setk(P, "m", () => "c"); }
  const c = Object.create(P);
  function call(o) { return o.m(); } function get(o) { return o.m; } function callk(o, k) { return o[k](); }
  const r = [];
  for (let i = 0; i < 50; i++) { call(c); get(c)(); callk(c, "m"); }
  set(P, () => "d"); r.push(call(c), get(c)(), callk(c, "m"));
  setk(P, "m", () => "e"); r.push(call(c), get(c)(), callk(c, "m"));
  for (let i = 0; i < 50; i++) { set(P, () => "f" + i); r[6] = call(c); setk(P, "m", () => "g" + i); r[7] = call(c); }
  return r;
}
out("plain", sealedLate((o) => o)); out("sealed", sealedLate(Object.seal)); out("noext", sealedLate(Object.preventExtensions));
out("dict", sealedLate((o) => { o.z = 1; delete o.z; return o; }));
out("shared", sealedLate((o) => { Object.seal({ m() {}, n: 1 }); return Object.seal(o); }));
// the same, with the prototype given through a class and setPrototypeOf
function viaClass(seal) {
  const P = seal({ m() { return "a"; } }); function set(o, f) { o.m = f; } for (let i = 0; i < 50; i++) set(P, () => "b");
  function F() {} F.prototype = P; const c = new F(), d = {}; Object.setPrototypeOf(d, P); const e = { __proto__: P };
  function call(o) { return o.m(); } for (let i = 0; i < 60; i++) { call(c); call(d); call(e); }
  set(P, () => "x"); return [call(c), call(d), call(e)];
}
for (const s of [(o) => o, Object.seal, Object.preventExtensions]) out("class", viaClass(s));
// static methods of functions, sealed classes
function stat(seal) {
  class A { static m() { return "a"; } } seal(A); class B extends A {} function set(o, f) { o.m = f; } function call(o) { return o.m(); }
  for (let i = 0; i < 50; i++) { call(B); call(A); } set(A, () => "b"); const r = [call(B), call(A)];
  for (let i = 0; i < 50; i++) { set(A, () => "c" + i); r[2] = call(B); r[3] = call(A); } return r;
}
for (const s of [(o) => o, Object.seal, Object.preventExtensions]) out("static", stat(s));
// attributes and kinds changed under a cache
function redefine(change) {
  const P = { v: 1, w: 2 }; const c = Object.create(P); function get(o) { return o.v; } function put(o, x) { o.v = x; }
  for (let i = 0; i < 50; i++) { get(P); get(c); put(Object.create(P), i); put(P, 1); }
  change(P); let t = []; const n = Object.create(P); try { put(n, 9); } catch (e) { t.push(e.constructor.name); } t.push(Object.hasOwn(n, "v"), get(n), get(c), get(P));
  try { put(P, 7); } catch (e) { t.push(e.constructor.name); } t.push(get(P), get(c)); return t;
}
const changes = { readonly: (P) => Object.defineProperty(P, "v", { writable: false }), getter: (P) => Object.defineProperty(P, "v", { get() { return "g"; } }),
  setter: (P) => Object.defineProperty(P, "v", { get() { return "g"; }, set(x) { this.s = x; } }), del: (P) => delete P.v, freeze: (P) => Object.freeze(P), seal: (P) => Object.seal(P),
  proto: (P) => { delete P.v; Object.setPrototypeOf(P, { v: "up" }); }, protoRo: (P) => { delete P.v; Object.setPrototypeOf(P, Object.freeze({ v: "up" })); },
  back: (P) => { Object.defineProperty(P, "v", { get() { return "g"; }, configurable: true }); Object.defineProperty(P, "v", { value: 5, writable: true }); },
  addDel: (P) => { P.zz = 1; delete P.zz; P.v = 3; } };
for (const k in changes) out(k, redefine(changes[k])), out(k + " sealed first", (() => { try { return redefine((P) => { Object.preventExtensions(P); changes[k](P); }); } catch (e) { return e.constructor.name; } })());
// an absent name that comes to be, at every height
function absent(add) {
  const A = {}, B = Object.create(A), C = Object.create(B); function get(o) { return o.q; } function has(o) { return "q" in o; } for (let i = 0; i < 50; i++) { get(C); has(C); }
  add(A, B, C); return [get(C), has(C), get(B), get(A)];
}
out("absent", absent((A) => { A.q = 1; }), absent((A, B) => { B.q = 2; }), absent((A, B) => Object.setPrototypeOf(B, { q: 3 })), absent((A) => { A.r = 1; delete A.r; A.q = 4; }),
  absent((A) => Object.assign(A, { q: 5 })), absent((A) => Object.defineProperty(A, "q", { get() { return 6; } })), absent((A, B, C) => { Object.setPrototypeOf(C, { q: 7 }); }), absent((A) => { A["q"] = 8; }), absent((A) => { const k = "q"; A[k] = 9; }), absent((A) => Reflect.set(A, "q", 10)), absent((A) => Reflect.set({}, "q", 11, A)));
// the same where a dictionary receiver or link is read
function dicts() {
  const mk = () => { const o = { a: 1, b: 2, c: 3 }; delete o.b; return o; }; const P = mk(), c = Object.create(P), d = mk(); function get(o) { return o.b; } function ga(o) { return o.a; }
  for (let i = 0; i < 50; i++) { get(c); get(d); ga(c); ga(d); } const r = []; d.b = "own"; r.push(get(d), get(c)); P.b = "up"; r.push(get(c)); delete d.a; r.push(ga(d)); delete P.a; r.push(ga(c)); P.a = "again"; r.push(ga(c)); d.x = 1; d.a = "back"; r.push(ga(d));
  Object.setPrototypeOf(d, { a: 0, b: "np" }); delete d.b; r.push(get(d)); return r;
}
out("dicts", dicts());
