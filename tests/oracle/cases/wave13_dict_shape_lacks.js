"use strict";

// Tests ShapeLacks caching on stable mutable dictionary objects (after delete / many keys),
// followed by key addition, key deletion, and prototype mutation.

function makeDict(n, mode) {
  const o = { k0: 1, k1: 2, temp: 99, k2: 3 };
  if (mode === 0) delete o.temp;
  else if (mode === 1) {
    delete o.temp;
    o.extra = n;
  } else {
    delete o.k0;
    o.k0 = 10;
  }
  return o;
}

function probe(objs) {
  let acc = 0;
  for (let r = 0; r < 60; r++) {
    for (let i = 0; i < objs.length; i++) {
      const o = objs[i];
      // Polymorphic ShapeLacks + own reads across plain + dict shapes.
      const a = o.missingAlpha;
      const b = o.missingBeta;
      const c = o.missingGamma;
      const d = o.k1;
      acc += (a === undefined ? 1 : a) + (b === undefined ? 2 : b) + (c === undefined ? 3 : c) + (d | 0);
    }
  }
  return acc;
}

const pool = [];
for (let i = 0; i < 40; i++) {
  if (i % 4 === 0) pool.push({ k1: i + 1 });
  else if (i % 4 === 1) pool.push({ a: i, k1: i + 2 });
  else pool.push(makeDict(i, i % 3));
}

const r1 = probe(pool);

// Mutate one dictionary to add a previously absent key, delete an existing key.
pool[2].missingBeta = 100;
delete pool[3].k1;
const r2 = probe(pool);

// Repeatedly miss with Object.prototype shadowed, then restored.
Object.prototype.missingGamma = 77;
const r3 = probe(pool);
delete Object.prototype.missingGamma;
const r4 = probe(pool);

console.log(r1 + "|" + r2 + "|" + r3 + "|" + r4);
