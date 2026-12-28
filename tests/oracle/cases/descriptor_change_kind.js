// What a redefinition keeps of the property there was (ECMA-262 10.1.6.3),
// and what the string searches make of a regular expression (7.2.6).
const show = (o, k) => {
  const d = Object.getOwnPropertyDescriptor(o, k);
  for (const f of ["get", "set"]) if (f in d) d[f] = typeof d[f];
  console.log(JSON.stringify(d));
};
const accessor = (extra) => Object.defineProperty({}, "a", { get() { return 1; }, set(v) {}, configurable: true, ...extra });

const data = accessor();
Object.defineProperty(data, "a", { value: 2 });
show(data, "a");
const enumerable = accessor({ enumerable: true });
Object.defineProperty(enumerable, "a", { value: 2, writable: true });
show(enumerable, "a");
const readOnly = accessor();
Object.defineProperty(readOnly, "a", { set: undefined });
show(readOnly, "a");
const writeOnly = accessor();
Object.defineProperty(writeOnly, "a", { get: undefined });
show(writeOnly, "a");
console.log(writeOnly.a);
const back = Object.defineProperty({ a: 1 }, "a", { get() { return 7; } });
show(back, "a");

for (const method of ["startsWith", "endsWith", "includes"]) {
  try {
    "/a/"[method](/a/);
  } catch (e) {
    console.log(method, e.name);
  }
  const plain = /a/;
  plain[Symbol.match] = false;
  console.log(method, "/a/"[method](plain));
  try {
    "a"[method]({ [Symbol.match]: true });
  } catch (e) {
    console.log(method, e.name);
  }
}

import({ toString() { throw "from toString"; } }).catch((e) => console.log(e));
