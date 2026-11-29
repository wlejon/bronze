function checkAll(xs) {
  let hits = 0;
  for (let i = 0; i < xs.length; ++i) {
    if (Array.isArray(xs[i])) hits++;
  }
  return hits;
}

function checkDetached(xs) {
  const fn = Array.isArray;
  let hits = 0;
  for (let i = 0; i < xs.length; ++i) {
    if (fn(xs[i])) hits++;
  }
  return hits;
}

class MyArr extends Array {}

const arr = [1, 2];
const sub = new MyArr(3);
const pArr = new Proxy(arr, {});
const pArrNested = new Proxy(pArr, {});
const pObj = new Proxy({ a: 1 }, {});
const rev = Proxy.revocable([], {});
rev.revoke();

const mixed = [
  arr,
  [],
  sub,
  Array.prototype,
  {},
  { length: 0 },
  null,
  undefined,
  0,
  NaN,
  true,
  false,
  'hello',
  () => {},
  new Int32Array(2),
  new Map(),
  pArr,
  pArrNested,
  pObj,
];

let total = 0;
for (let k = 0; k < 200; ++k) {
  total += checkAll(mixed);
  total += checkDetached(mixed);
}
console.log('total', total);

console.log('Array.prototype', Array.isArray(Array.prototype));
console.log('Proxy(arr)', Array.isArray(pArr));
console.log('Proxy(Proxy(arr))', Array.isArray(pArrNested));
console.log('Proxy(obj)', Array.isArray(pObj));
console.log('Subclass', Array.isArray(sub));
console.log('TypedArray', Array.isArray(new Int32Array(1)));

for (let i = 0; i < 50; ++i) {
  try {
    Array.isArray(rev.proxy);
    console.log('revoked', 'no-throw');
  } catch (e) {
    if (i === 0 || i === 49) console.log('revoked', i, e instanceof TypeError);
  }
}

// 0-arg, 2-arg, Object.create(Array.prototype), and Proxy getPrototypeOf trap.
let extraEval = 0;
console.log('zeroArgs', Array.isArray());
console.log('twoArgs', Array.isArray([], ++extraEval), extraEval);
console.log('derivedProto', Array.isArray(Object.create(Array.prototype)));
const protoTrapProxy = new Proxy({}, { getPrototypeOf() { return Array.prototype; } });
console.log('protoTrapProxy', Array.isArray(protoTrapProxy));
