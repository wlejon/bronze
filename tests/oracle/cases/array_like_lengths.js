// An array-like's length goes to 2^53 - 1 and its indices with it; an array's
// stops at 2^32 - 1.
const MAX = Number.MAX_SAFE_INTEGER;
const name = (f) => {
  try {
    return f();
  } catch (e) {
    return e.name;
  }
};
const P = Array.prototype;

const far = { length: 2 ** 53 + 2, [MAX - 1]: "last", [MAX - 2]: "before" };
console.log(P.at.call(far, -1), P.indexOf.call(far, "last", -2), P.includes.call(far, "before", -3));
console.log(P.lastIndexOf.call(far, "last", -1), P.slice.call(far, -2));

const pushed = { length: MAX - 1 };
console.log(P.push.call(pushed, "x"), pushed.length, pushed[MAX - 1]);
console.log(name(() => P.push.call(pushed, "y")), pushed.length);

const popped = { length: MAX, [MAX - 1]: "end" };
console.log(P.pop.call(popped), popped.length);

const spliced = { length: MAX, [MAX - 1]: "z" };
console.log(P.splice.call(spliced, MAX - 1, 1), spliced.length);
console.log(name(() => P.splice.call({ length: MAX }, 0, 0, 1)));
console.log(name(() => P.unshift.call({ length: MAX }, 1)));

const spread = { length: MAX, [Symbol.isConcatSpreadable]: true };
console.log(name(() => [1].concat(spread)));
for (const method of ["toReversed", "toSorted", "toSpliced"]) {
  console.log(method, name(() => P[method].call({ length: 2 ** 32 })));
}
console.log("with", name(() => P.with.call({ length: 2 ** 32 }, 0, 0)));
console.log("toSpliced", name(() => P.toSpliced.call({ length: MAX }, 0, 0, 1)));
console.log(name(() => P.map.call({ length: 2 ** 32 }, (x) => x)));
console.log(name(() => Array.from({ length: 2 ** 32 })));

console.log([1, 2, 1].lastIndexOf(1, undefined), [1, 2, 1].lastIndexOf(1));
console.log(P.slice.call({ length: 3, 1: "b" }), P.concat.call("s", ["t"]).length);
