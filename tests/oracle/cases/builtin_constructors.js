// Only a constructor has a [[Construct]] and a `prototype`; a bound function
// has its target's.
function tries(f) {
  try { return String(f()); } catch (e) { return e.name; }
}
console.log(tries(() => new Math.max()), tries(() => new parseInt("1")), tries(() => new Date.UTC(2026)));
console.log(tries(() => new Array.isArray([])), tries(() => new "a".at(0)), tries(() => new [].map()));
console.log("prototype" in Math.max, "prototype" in Object.keys, "prototype" in Array.prototype.slice);
console.log("prototype" in Map, "prototype" in Date, "prototype" in Promise);

function constructs(f) {
  try { Reflect.construct(function () {}, [], f); return true; } catch { return false; }
}
console.log([Math.max, Object.keys, JSON.parse, Date.UTC, Reflect.construct].map(constructs).join());
console.log([Object, Array, Map, Date, RegExp, Error, Promise, Uint8Array, Proxy].map(constructs).join());
try { class A extends Math.max {} console.log("made"); } catch (e) { console.log(e.name); }

class Pair {
  constructor(a, b) { this.sum = a + b; this.by = new.target === Pair ? "Pair" : new.target.name; }
}
const Bound = Pair.bind(null, 40);
console.log(constructs(Bound), constructs(Math.max.bind(null)), constructs((() => 0).bind(null)));
console.log(new Bound(2).sum, Reflect.construct(Bound, [2]).sum, Reflect.construct(Bound, [2]).by);
class Other {}
const o = Reflect.construct(Bound, [2], Other);
console.log(o.sum, o.by, o instanceof Other, o instanceof Pair);
console.log(new (new Proxy(Bound, {}))(3).sum, tries(() => new (Math.max.bind(null))()));
const m = Reflect.construct(Map.bind(null), [], Other);
Map.prototype.set.call(m, 1, 2);
console.log(Object.getPrototypeOf(m) === Other.prototype, Map.prototype.get.call(m, 1));
console.log(Reflect.construct(Map, [], Pair.bind(null)) instanceof Map);
class Words extends Array {}
console.log(Reflect.construct(Words, [3], Pair.bind(null)) instanceof Words, Reflect.construct(Words, [3], Pair.bind(null)).length);
const seen = [];
const Watched = new Proxy(Map, { get(t, k, r) { seen.push(String(k)); return Reflect.get(t, k, r); } });
const w = new Watched([[1, "one"]]);
console.log(w instanceof Map, w.get(1), seen.join());
console.log(new (new Proxy(Uint8Array, {}))(4).length, new (new Proxy(Words, {}))(1, 2, 3).length);
