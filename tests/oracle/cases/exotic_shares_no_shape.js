// One read site takes plain objects and exotic ones over one prototype, made in
// every way: what is remembered of the one never answers for the other.
const bad = [];
const mk = [["Reflect.construct", (B, a, P) => { function N() { } N.prototype = P; return Reflect.construct(B, a, N); }],
  ["setPrototypeOf", (B, a, P) => Object.setPrototypeOf(new B(...a), P)],
  ["__proto__", (B, a, P) => { const o = new B(...a); Object.defineProperty(o, "__proto__", Object.getOwnPropertyDescriptor(Object.prototype, "__proto__")); o.__proto__ = P; delete o.__proto__; return o; }],
  ["class", (B, a, P) => { class X extends B { } Object.setPrototypeOf(X.prototype, P); return new X(...a); }]];
const plain = [(P) => Object.create(P), (P) => ({ __proto__: P }), (P) => { function N() { } N.prototype = P; return new N; }, (P) => Object.setPrototypeOf({}, P)];
const bases = [["String", String, ["xy"]], ["Uint8Array", Uint8Array, [[7, 8]]], ["Array", Array, [7, 8]], ["BigInt64Array", BigInt64Array, [2]]];
for (const [bn, B, a] of bases) for (const [mn, m] of mk) for (let pi = 0; pi < 4; pi++) for (const k of ["0", "1", "length", 0, 1, "9", 9, "-0", "1.5", "z"]) for (const order of [0, 1]) for (const named of [0, 1]) {
  const P = { [k]: "proto", __proto__: B === String ? null : Object.prototype };
  let x; try { x = m(B, a, P); } catch (e) { continue; }
  const o = plain[pi](P); if (named) { o.q = 1; x.q = 1; }
  const rd = (o, k) => o[k], has = (o, k) => k in o;
  const wx = Object.getOwnPropertyDescriptor(x, k), canon = typeof k === "number" || String(Number(k)) === k || k === "-0";
  const isTA = ArrayBuffer.isView(x), want = wx ? wx.value : isTA && canon ? undefined : "proto";
  let r = [];
  for (let i = 0; i < 6; i++) { const s = order ? [rd(o, k), rd(x, k)] : [rd(x, k), rd(o, k)].reverse(); r.push(s[0] === "proto" && s[1] === want && has(o, k) && has(x, k) === (want !== undefined)); }
  if (r.includes(false)) bad.push([bn, mn, pi, k, order, named, r].join());
}
console.log(bad.length, bad.slice(0, 20).join("\n"));
