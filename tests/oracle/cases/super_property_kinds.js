// `super` in methods, accessors, static members, arrows and object literals:
// what it reads, whom it calls, where it writes, and in which order.
// (`super[key] += 1` makes a property key of `key` once, 6.2.5.5 GetValue;
// V8 does it twice.)
const log = (...a) => console.log(...a.map((x) => typeof x === "string" ? x : typeof x === "symbol" ? x.toString() : JSON.stringify(x) ?? String(x)));
const attempt = (f) => { try { return f(); } catch (e) { return e.constructor.name; } };
const seen = [];
class A {
  get g() { return ["g", this.tag]; }
  set s(v) { seen.push(["s", this.tag, v]); }
  get only() { return 1; }
  m() { return ["A.m", this.tag, arguments.length]; }
  static sm() { return ["A.sm", this.name]; }
  static get sg() { return this.name; }
}
A.prototype.data = 5; Object.defineProperty(A.prototype, "ro", { value: 1, writable: false });
A.prototype[2] = "two";
const sym = Symbol("y"); A.prototype[sym] = function () { return ["sym", this.tag]; };
class B extends A {
  constructor(tag) { super(); this.tag = tag; }
  read(k) { return super[k]; }
  readG() { return super.g; }
  readData() { return super.data; }
  readNone() { return super.none; }
  write(k, v) { "use strict"; super[k] = v; return Object.prototype.hasOwnProperty.call(this, k); }
  writeS(v) { super.s = v; }
  writeOnly(v) { super.only = v; }
  writeData(v) { super.data = v; return [super.data, this.data, Object.keys(this)]; }
  writeRo(v) { super.ro = v; }
  call() { return super.m(1, 2); }
  callK(k, ...a) { return super[k](...a); }
  inc() { super.data++; return this.data; }
  comp() { super.data += 10; return this.data; }
  logic() { super.nothing ??= 7; super.data &&= 8; super.data ||= 9; return [this.nothing, this.data]; }
  opt() { return [super.nope?.(), super.m?.(1), super.data?.x]; }
  arrow() { return (() => (() => super.g)())(); }
  nested() { return { f: () => super.m() }.f(); }
  destr() { [super.d1, super["d2"]] = [1, 2]; ({ a: super.d3 } = { a: 3 }); return [this.d1, this.d2, this.d3]; }
  forIn() { const r = []; for (super.it in { p: 1, q: 2 }) r.push(this.it); return r; }
  tpl() { return super.t`x${1}`; }
  del() { delete super.x; }
  del2(k) { delete super[k]; }
  typ() { return [typeof super.m, typeof super.zip]; }
  static sm() { return super.sm(); }
  static r() { return super.sg; }
  static w() { super.fresh = 3; return [Object.hasOwn(this, "fresh"), Object.hasOwn(A, "fresh")]; }
  static { seen.push(super.sm()); }
  field = super.data; static sf = super.sg;
  ["x" + 1] = () => super.g;
}
A.prototype.t = function (s, v) { return [s[0], s.raw[1], v, this.tag]; };
const b = new B("b");
for (let i = 0; i < 6; ++i) {
  const o = new B("b" + i);
  log(o.read("g"), o.read("data"), o.read(2), o.read("2"), attempt(() => o.read(sym) === A.prototype[sym]), String(o.read("toString") === Object.prototype.toString), String(o.read("none")), o.read("constructor") === A);
  log(o.readG(), o.readData(), String(o.readNone()), o.call(), o.callK("m"), o.callK("m", 1, 2, 3), o.callK(sym), attempt(() => o.callK("none")), attempt(() => o.callK("data")));
  o.writeS(i); log(attempt(() => o.writeOnly(1)), attempt(() => o.writeRo(1)), attempt(() => o.write("only", 1)), attempt(() => o.write("ro", 1)), o.write("w", i), o.write(3, i), o.write(sym, i), Object.keys(o));
  log(o.writeData(i)); log(o.inc(), o.comp(), o.logic(), o.opt(), o.arrow(), o.nested(), o.destr(), o.forIn(), o.tpl(), attempt(() => o.del()), attempt(() => o.del2("a")), o.typ(), o.field, o.x1());
}
log(B.sm(), B.r(), B.w(), B.sf, seen);
// the home object's prototype changes
const P1 = { v: 1, f() { return "P1" + this.n; } }, P2 = { get v() { return "P2" + this.n; }, f() { return "P2" + this.n; } };
const H = { __proto__: P1, n: "h", rd() { return super.v; }, f() { return super.f(); }, wr(x) { super.v = x; return Object.getOwnPropertyNames(this); } };
for (let i = 0; i < 4; ++i) log(H.rd(), H.f()); Object.setPrototypeOf(H, P2); for (let i = 0; i < 4; ++i) log(H.rd(), H.f());
const other = { __proto__: H, n: "o" }; log(other.rd(), other.f()); P2.f = () => "new"; log(H.f(), other.f()); delete P2.f; log(attempt(() => H.f()));
Object.setPrototypeOf(H, null); log(attempt(() => H.rd()), attempt(() => H.f()), attempt(() => H.wr(1)));
// receivers that are not objects
const rd = H.rd, wr = H.wr; Object.setPrototypeOf(H, { get v() { "use strict"; return typeof this; } });
log(attempt(() => rd.call(5)), attempt(() => rd.call(undefined)), attempt(() => rd.call("s")), attempt(() => rd.call({})));
const SH = { __proto__: {}, w(x) { "use strict"; super.zz = x; return "wrote"; } }; log(attempt(() => SH.w.call(5, 1)), attempt(() => SH.w.call(undefined, 1)), attempt(() => SH.w.call(Object.freeze({}), 1)), attempt(() => SH.w.call({}, 1)));
// receiver has its own
const acc = { __proto__: null, get zz() { return 1; }, set zz(v) { seen.push("never"); } }; log(attempt(() => SH.w.call(acc, 1)));
const rr = Object.defineProperty({}, "zz", { value: 1, writable: false, configurable: true }); log(attempt(() => SH.w.call(rr, 2)), rr.zz);
const ne = Object.defineProperty({}, "zz", { value: 1, writable: true, enumerable: false, configurable: true }); log(attempt(() => SH.w.call(ne, 2)), ne.zz, Object.keys(ne));
// arrays, typed arrays, functions, proxies as receivers and parents
class L extends Array { set0(v) { super[0] = v; return [this.length, this[0]]; } len(n) { super.length = n; return this.length; } push(...a) { return super.push(...a) + 100; } get0() { return super[0]; } }
const l = new L(); log(l.set0(4), l.push(1, 2), l.len(1), String(l.get0()), l.get0 === L.prototype.get0, l);
class U extends Uint8Array { put(i, v) { super[i] = v; return this[i]; } g(i) { return super[i]; } } const u = new U(2); log(attempt(() => u.put(0, 7)), String(u.g(0)), attempt(() => String(u.put(5, 1))));
const tr = []; const PX = new Proxy({ q: 1 }, { get(t, k, r) { tr.push(["get", String(k), r === hp]); return 5; }, set(t, k, v, r) { tr.push(["set", String(k), v, r === hp]); return k !== "bad"; } });
const hp = { __proto__: PX, r() { return super.q; }, w() { super.q = 2; }, bad() { "use strict"; super.bad = 1; } }; log(hp.r(), attempt(() => hp.w()), attempt(() => hp.bad()), tr);
const pr = []; const thisProxy = new Proxy({}, { defineProperty(t, k, d) { pr.push([k, d]); return Reflect.defineProperty(t, k, d); }, getOwnPropertyDescriptor(t, k) { pr.push(["gopd", k]); return Reflect.getOwnPropertyDescriptor(t, k); } }); log(attempt(() => SH.w.call(thisProxy, 1)), attempt(() => SH.w.call(thisProxy, 2)), pr);
// order of evaluation
const ev = []; const key = { toString() { ev.push("key"); return "kk"; } };
class O1 { get kk() { ev.push("get"); return (v) => ev.push("call" + v); } set kk(v) { ev.push("set" + v); } }
class O2 extends O1 { a() { super[(ev.push("k"), key)] = (ev.push("v"), 1); } b() { super[(ev.push("k"), key)]((ev.push("arg"), 2)); } c() { super[key] += 1; } d() { return super[key]?.(ev.push("arg")); } }
const o2 = new O2(); o2.a(); log(ev.splice(0)); o2.b(); log(ev.splice(0)); o2.c(); log(ev.splice(0)); o2.d(); log(ev.splice(0));
class C1 extends A { constructor() { const f = () => super.g; let r; try { f(); } catch (e) { r = e.constructor.name; } try { super[(ev.push("evald"), "x")]; } catch (e) { r += e.constructor.name; } super(); this.r = r; } } log(new C1().r, ev.splice(0));
class C2 extends A { constructor() { try { super.x = ev.push("rhs"); } catch (e) { ev.push(e.constructor.name); } super(); } } new C2(); log(ev.splice(0));
// null heritage
class N extends null { static a() { return super.name; } b() { return super.x; } constructor() { return Object.create(N.prototype); } } log(attempt(() => new N().b()), String(N.a()));
