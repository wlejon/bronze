// Any object may be a property descriptor, or hold several (ECMA-262 6.2.6.5,
// 20.1.2.3.1): an array, a function, an arguments object, a proxy.
function described(d) {
  const o = Object.defineProperty({}, "x", d);
  return JSON.stringify(Object.getOwnPropertyDescriptor(o, "x"));
}
const list = [];
list.value = 3;
list.enumerable = true;
console.log(described(list));
const fn = () => {};
fn.get = () => 1;
console.log(typeof Object.getOwnPropertyDescriptor(Object.defineProperty({}, "x", fn), "x").get);
console.log(described(new Proxy({ value: 4 }, {})), described(new Map()), described(/r/));
class Inherits extends Array {
  get value() {
    return this.length;
  }
}
console.log(described(new Inherits(1, 2, 3)));

// `in` on an array asks the chain it has.
const marked = [1];
marked[Symbol.isConcatSpreadable] = false;
const orphan = Object.setPrototypeOf([1], null);
console.log("value" in new Inherits(), "map" in new Inherits(), "nothing" in new Inherits());
console.log(Symbol.isConcatSpreadable in marked, Symbol.iterator in marked, Symbol.isConcatSpreadable in []);
console.log("map" in orphan, "toString" in orphan, "length" in orphan, 0 in orphan, Symbol.iterator in orphan);

const several = Object.defineProperties({}, [{ value: "a", enumerable: true }, { value: "b" }]);
console.log(several[0], several[1], Object.keys(several).join());
const statics = () => {};
statics.p = { value: 5 };
console.log(Object.create(null, statics).p, Object.getOwnPropertyNames(Object.defineProperties({}, 7)).length);

for (const bad of [1, "s", null, undefined]) {
  try {
    Object.defineProperty({}, "x", bad);
  } catch (e) {
    console.log(e.name);
  }
}

// `null[key]` is refused before the key is converted.
const key = {
  toString() {
    console.log("converted");
    return "k";
  },
};
for (const f of [() => null[key], () => undefined[key]++, () => (null[key] += 1)]) {
  try {
    f();
  } catch (e) {
    console.log(e.name);
  }
}

// A logical assignment names an anonymous function.
let a = 1;
let b;
let c = 0;
a &&= () => {};
b ??= function () {};
c ||= class {};
console.log(a.name, b.name, c.name);
