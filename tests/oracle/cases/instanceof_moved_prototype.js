// instanceof follows the prototype chain as it is now.
const mk = { fn: () => function () { }, arrow: () => () => 1, cls: () => class { }, sub: () => class extends Array { }, arr: () => [1], obj: () => ({}), map: () => new Map, view: () => new Uint8Array(1), date: () => new Date, str: () => Object("s"), re: () => /a/, px: () => new Proxy({}, {}), bound: () => (function () { }).bind(1), prom: () => Promise.resolve(), err: () => new Error("x"), bi: () => Object(1n), ab: () => new ArrayBuffer(2) };
const is = (o, C) => o instanceof C;
for (const n in mk) {
  const a = mk[n](); const s = [is(a, Object), a instanceof Object, is(a, Function), is(a, Array)];
  Object.setPrototypeOf(a, null); s.push(is(a, Object), a instanceof Object, is(a, Function), is(a, Array), is(a, Map), Object.getPrototypeOf(a));
  Object.setPrototypeOf(a, Map.prototype); s.push(is(a, Object), is(a, Map), is(a, Function), is(a, Array), Object.getPrototypeOf(a) === Map.prototype, Map.prototype.isPrototypeOf(a));
  const b = mk[n](); Object.setPrototypeOf(b, a); s.push(is(b, Object), is(b, Map), is(b, Function), is(b, Array));
  console.log(n, s.join());
}
