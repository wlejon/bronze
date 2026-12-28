// A builtin called while its own arguments change the receiver, and calls of
// builtins across a yield, an await and a throw.
const log = (...a) => console.log(JSON.stringify(a));
const mine = () => "mine";
{
  const r = [];
  const own = (o, k) => { o[k] = mine; return 1; };
  const swap = (o, k) => { Object.setPrototypeOf(o, { [k]: mine }); return 1; };
  for (const change of [own, swap]) {
    for (let i = 0; i < 3; i++) {
      const a = [5, 1]; r.push(a.push(change(a, "push")), a.length, a.push === mine);
      const b = [5, 1]; r.push(b.indexOf(change(b, "indexOf")));
      const s = [5]; r.push(s.push(...[change(s, "push"), 7]), s.length);
      const m = new Map([[1, "one"]]); r.push(m.get(change(m, "get")));
      const n = new Map([[1, "one"]]); r.push(n.has(change(n, "has")));
      const t = new Set([1]); r.push(t.has(change(t, "has")));
      const u = new Set([2]); r.push(u.add(change(u, "add")) === u);
      const v = new Map(); r.push(v.set(change(v, "set"), 2) === v);
      const x = /1/; r.push(x.test(change(x, "test")));
      const d = new DataView(new ArrayBuffer(8)); r.push(d.getInt8(change(d, "getInt8")));
      const e = new DataView(new ArrayBuffer(8)); r.push(e.setInt8(change(e, "setInt8"), 4));
    }
  }
  log("changed", r);
}
{
  function* g(a, s, m) { a.push(yield 1); m.set(yield 2, yield 3); return [a, s.charCodeAt(yield 4), m.get(yield 5), s.concat(yield 6, yield 7)]; }
  const it = g([0], "abc", new Map());
  let n = it.next(); const seen = [];
  for (const v of [10, "k", "v", 1, "k", "x", "y"]) { seen.push(n.value); n = it.next(v); }
  log("yield", seen, n);
}
{
  const bad = () => { throw new RangeError("no"); };
  const r = [];
  for (const f of [() => [1].push(bad()), () => "s".charAt(bad()), () => new Map().get(bad()), () => [].nope(bad()), () => [].nope(r.push("ran")), () => undefined.push(bad())]) {
    try { f(); } catch (e) { r.push(e.constructor.name); }
  }
  log("throws", r);
}
{
  const o = { x: 1 }, r = [];
  const like = { push(v) { return ["mine", v]; }, get(k) { return ["get", k]; }, has: () => "has", charCodeAt: (i) => i, set: (a, b) => a + b };
  for (let i = 0; i < 3; i++) for (const q of [like, [1], "zq", new Map([[1, 9]]), new Set([1]), new WeakMap(), 5]) {
    for (const f of [() => q.push(o.x), () => q.get(o.x), () => q.has(o.x), () => q.charCodeAt(o.x), () => q.set(o.x, o.x) === q]) {
      try { r.push(f()); } catch (e) { r.push(e.message.slice(0, 40)); }
    }
  }
  log("kinds", r.length, r.slice(0, 35), r.slice(-35).join() === r.slice(35, 70).join());
}
(async () => {
  const a = [1], m = new Map();
  a.push(await 2); m.set(await "k", await 3); a.push(m.get(await "k"));
  log("await", a);
})();
{
  const k = {}, o = { k }, r = [];
  for (let i = 0; i < 3; i++) {
    const m = new WeakMap(), s = new WeakSet();
    r.push(m.set(o.k, o.k) === m, m.get(o.k) === k, m.has(o.k), s.has(o.k), s.add(o.k) === s, s.has(o.k), m.get(o.none));
    try { s.add(o.none); } catch (e) { r.push(e.constructor.name); }
  }
  log("weak", r);
}
