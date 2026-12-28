// `o[k] = v` for every kind of object, key and value, each the same site.
const log = (...a) => console.log(...a.map((x) => typeof x === "string" ? x : Object.is(x, -0) ? "-0" : typeof x === "symbol" ? x.toString() : typeof x === "bigint" ? x + "n" : JSON.stringify(x) ?? String(x)));
const attempt = (f) => { try { f(); return "ok"; } catch (e) { return e.constructor.name; } };
function put(o, k, v) { "use strict"; o[k] = v; }
function sp(o, k, v) { o[k] = v; }
const keys = ["x", "0", "1", "01", "-0", "1.5", 0, -0, 1, 1.5, -1, NaN, Infinity, 4294967295, 4294967296, 1e21, true, null, undefined, 10n, "length", "NaN", "Infinity", "-1", "4294967295"];
const show = (o) => Object.getOwnPropertyNames(o).map((k) => k + "=" + String(o[k])).join(",");
for (const make of [() => ({}), () => [], () => [1, 2], () => new Uint8Array(2), () => new Float64Array(2), () => new String("ab"), () => function f() {}, () => new Map(), () => /x/, () => new Date(0), () => Object.create(null), () => new Proxy({}, {}), () => (class {})]) {
  for (const k of keys) {
    const o = make();
    for (let round = 0; round < 3; ++round) {
      const r = attempt(() => put(o, k, 7 + round));
      if (round === 2) log(Object.prototype.toString.call(o), typeof k, String(k), r, Object.getOwnPropertyNames(o).filter((n) => n !== "stack").length > 40 ? "many" : show(o).slice(0, 90));
    }
  }
}
// values into every kind of typed array
const vals = [0, -0, 1.5, 2.5, 0.5, -0.5, 254.5, 255.5, 255, 256, -1, 1e10, -1e10, 2 ** 31, 2 ** 32, 2 ** 53, 2 ** 63, 2 ** 64 + 4096, -(2 ** 63), 1e300, NaN, Infinity, -Infinity, 16777217, 1e-46, 3.4028235677973366e38, "12", "x", null, undefined, true, { valueOf() { return 3; } }];
for (const T of [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, Float32Array, Float64Array]) {
  const a = new T(1);
  log(T.name, vals.map((v) => { put(a, 0, v); return Object.is(a[0], -0) ? "-0" : String(a[0]); }).join(" "));
}
for (const T of [BigInt64Array, BigUint64Array]) { const a = new T(1); log(T.name, [1n, -1n, 2n ** 64n + 3n, "5", true, 1, null, undefined, "z"].map((v) => attempt(() => put(a, 0, v)) + String(a[0])).join(" ")); }
// prototypes: setters, getters, read-only names, elements
const seen = [];
const p = { set s(v) { seen.push(["s", v, this === child]); }, get g() { return 1; } };
Object.defineProperty(p, "ro", { value: 1, writable: false });
Object.defineProperty(p, 3, { set(v) { seen.push(["3", v]); } });
Object.defineProperty(p, 4, { value: 9, writable: false });
const sym = Symbol("q"); Object.defineProperty(p, sym, { set(v) { seen.push(["q", v]); } });
const child = Object.create(p);
for (let i = 0; i < 4; ++i) for (const k of ["s", "g", "ro", 3, 4, "3", "4", sym, "own"]) seen.push([String(k), attempt(() => put(child, k, i))]);
log(seen); log(show(child));
// an entry learnt, then the chain changes
function mk() { return Object.create(late); }
const late = {}; for (let i = 0; i < 5; ++i) put(mk(), "z", i);
let hits = 0; Object.defineProperty(late, "z", { set(v) { hits += v; }, configurable: true }); const a1 = mk(); put(a1, "z", 5); log(hits, show(a1));
Object.defineProperty(late, "z", { value: 1, writable: false }); const a2 = mk(); log(attempt(() => put(a2, "z", 5)), show(a2));
delete late.z; const a3 = mk(); put(a3, "z", 6); log(show(a3));
// integrity
for (const seal of [Object.freeze, Object.seal, Object.preventExtensions]) for (const o of [seal({ a: 1 }), seal([1]), seal(Object.assign(() => 0, { a: 1 }))]) for (const k of ["a", "b", 0, 1]) log(seal.name, Array.isArray(o), String(k), attempt(() => put(o, k, 2)), String(o[k]));
// order: object, key, value, then ToObject before ToPropertyKey
const ev = []; const K = { toString() { ev.push("key"); return "k"; } };
log(attempt(() => { (ev.push("o"), null)[(ev.push("k"), K)] = (ev.push("v"), 1); }), ev);
const ev2 = []; const T2 = { get o() { ev2.push("o"); return {}; } }; T2.o[(ev2.push("k"), { toString() { ev2.push("ts"); return "k"; } })] = (ev2.push("v"), 1); log(ev2);
// primitives
for (const b of ["str", 1, true, 1n, sym]) for (const k of ["a", 0, "length", 9]) log(typeof b, String(k), attempt(() => put(b, k, 1)));
// arrays: holes and appends with an index on the prototype
const arr = [, 1]; const got = []; Object.setPrototypeOf(arr, Object.create(Array.prototype, { 0: { set(v) { got.push(v); } }, 2: { value: 5, writable: false } }));
log(attempt(() => put(arr, 0, 1)), attempt(() => put(arr, 2, 1)), attempt(() => put(arr, 3, 1)), got, arr.length, 0 in arr);
const big = []; put(big, 4294967295, 1); log(big.length, Object.keys(big)); put(big, 70000, 2); log(big.length);
log(attempt(() => put([], "length", -1)), attempt(() => put([], "length", 1.5)));
const ctl = [1, 2, 3]; put(ctl, "length", 1); log(ctl); put(ctl, ctl.length, 5); log(ctl);
// typed arrays: values convert before the index is looked at
const cv = []; put(new Uint8Array(1), 5, { valueOf() { cv.push("v"); return 1; } }); put(new Uint8Array(1), "-0", { valueOf() { cv.push("w"); return 1; } }); log(cv);
const viewChild = Object.create(new Uint8Array(1)); put(viewChild, 0, 3); put(viewChild, 5, 3); put(viewChild, "q", 3); log(show(viewChild));
// proxies
const tr = []; const px = new Proxy({}, { set(t, k, v, r) { tr.push([String(k), typeof k, v, r === px]); return k !== "no"; } });
for (const k of [1, "a", sym, 1.5, "no"]) tr.push(attempt(() => put(px, k, 1))); put(Object.create(px), "in", 2); log(tr);
// the same keys sloppily
sp(Object.freeze({ a: 1 }), "a", 2); sp(child, "g", 1); sp("s", 0, 1); log("sloppy done");
// what the same site is given in turn
const mixed = [{}, [], new Uint8Array(4), new Float32Array(4), {}, [1, 2, 3]]; for (let i = 0; i < 24; ++i) put(mixed[i % 6], i % 4, i + 0.5); log(mixed.map((m) => Array.from({ length: 4 }, (_, i) => String(m[i])).join()));
// compound forms
const c = { n: 1, s: "a" }; for (const k of ["n", "s", "u"]) { c[k] += 1; c[k]++; c[k] ??= 4; c[k] &&= c[k] + "!"; } log(show(c));
