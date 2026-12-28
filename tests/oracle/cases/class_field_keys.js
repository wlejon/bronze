// The name of a computed class field is evaluated and made a property key once,
// where the class is; elements keep their order; `prototype` is refused.
const log = [];
const key = (name) => ({ toString() { log.push(name); return name; } });

class A {
  [key("a")] = 1;
  static [key("b")] = 2;
  [key("c")]() { return 3; }
  static [key("d")]() { return 4; }
  [key("e")];
}
console.log(log.join(), Object.keys(new A()).join(), Object.keys(new A()).join());
console.log(A.b, new A().c(), A.d(), log.length);

let n = 0;
class B { [`k${n++}`] = n; }
console.log(n, JSON.stringify(new B()), JSON.stringify(new B()));

function make(name) {
  return class { [name] = name; static [name + "S"] = this.name; };
}
const X = make("x"), Y = make("y");
console.log(JSON.stringify(new X()), JSON.stringify(new Y()), "xS" in X, "yS" in Y);

const s = Symbol("s");
class D extends A { [s] = 5; #p = 6; [`q`] = this.#p; get p() { return this.#p; } }
const d = new D();
console.log(d[s], d.q, d.p, d.a, Object.keys(d).join());

for (const make of [
  () => class { static ["proto" + "type"]() {} },
  () => class { static get ["proto" + "type"]() { return 1; } },
  () => class { static ["proto" + "type"] = 1; },
]) {
  try { make(); console.log("made"); } catch (e) { console.log(e.name); }
}
class Fine { ["proto" + "type"]() { return "ok"; } }
console.log(new Fine().prototype());

try { class E { [(() => { throw new RangeError("key"); })()] = 1; } console.log(E); } catch (e) { console.log(e.name, e.message); }

// A callable that is not a function object converts a key too.
const conv = { [Symbol.toPrimitive]: new Proxy(function (hint) { return hint; }, {}) };
console.log({ string: 1 }[conv], `${conv}`, Object.hasOwn({ string: 1 }, conv));

// What a loop walks is evaluated where its head's names are dead.
{
  const x = [1, 2];
  try { for (const x of x) console.log(x); } catch (e) { console.log(e.name); }
  try { for (let [x] of [x]) console.log(x); } catch (e) { console.log(e.name); }
  try { for (const x in { x }) console.log(x); } catch (e) { console.log(e.name); }
  for (var y of x) console.log(y);
  let probe;
  for (const x of [(probe = () => x, 7)]) console.log(x);
  try { probe(); console.log("read"); } catch (e) { console.log(e.name); }
}

// A default runs between two steps of the iterator.
const steps = [];
const it = {
  [Symbol.iterator]() {
    let i = 0;
    return {
      next() { steps.push("next" + ++i); return { value: undefined, done: false }; },
      return() { steps.push("return"); return {}; },
    };
  },
};
const [p = steps.push("p"), q = steps.push("q")] = it;
console.log(p, q, steps.join());

// The prototype a generator function makes.
function* g() { yield 1; }
async function* ag() {}
console.log(Object.hasOwn(g.prototype, "constructor"), [...g()].join());
console.log(Object.hasOwn(ag.prototype, "constructor"));
console.log(Object.getPrototypeOf(g.prototype) === Object.getPrototypeOf(function* () {}).prototype);

// An object that converts to a symbol names that symbol's property.
const names = { [Symbol.toPrimitive]: () => s };
console.log(Object.hasOwn(d, names), names in d, Reflect.has(d, names), d.hasOwnProperty(names), names in A);

// A `prototype` given to a function that has none.
const bound = function () {}.bind();
const arrow = () => {};
console.log(bound.prototype, arrow.prototype);
Object.defineProperty(bound, "prototype", { get() { return Array.prototype; } });
arrow.prototype = 8;
console.log(bound.prototype === Array.prototype, arrow.prototype);
console.log(Array.isArray(Object.getPrototypeOf(Reflect.construct(Object, [], bound))));
