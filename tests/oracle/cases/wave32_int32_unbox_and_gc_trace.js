'use strict';

// 1. Exercise speculated IsI32 / UnboxI32 / Number.isFinite / typeof === "number" /
// dynamic truthy across all corner-case JS numbers & non-numbers.
function dynamicIntAndNumberSuite() {
  const arr = [10, 20, 30, 40, 50];
  const inputs = [
    0, -0, 1, 4, -1, 2147483647, -2147483648, 2147483648, -2147483649,
    1.5, -1.5, NaN, 0 / 0, Infinity, -Infinity,
    '2', true, false, null, undefined, { x: 1 }, 3n
  ];

  let out = [];
  for (let i = 0; i < inputs.length; i++) {
    const v = inputs[i];
    const fin = Number.isFinite(v) ? 1 : 0;
    const isn = Number.isNaN(v) ? 1 : 0;
    const tnum = typeof v === 'number' ? 1 : 0;
    const tany = typeof v;
    const truthy = v ? 1 : 0;
    let indexed = -999;
    if (typeof v === 'number' && Number.isFinite(v)) {
      const n = (v | 0);
      if (n >= 0 && n < arr.length) indexed = arr[n];
    }
    let addRes = 0;
    if (typeof v !== 'bigint') addRes = ((v | 0) + 7) | 0;
    out.push(fin + ':' + isn + ':' + tnum + ':' + tany + ':' + truthy + ':' + indexed + ':' + addRes);
  }
  return out.join('|');
}

// 2. Heavy Plain object allocation & GC trace stress mixing unboxed doubles,
// NaNs, strings, nested young objects, overflow slots (> inline capacity),
// and dictionary objects under BRASS_GC_STRESS=alternate.
function gcPlainObjectTraceSuite() {
  const roots = [];
  for (let i = 0; i < 60; i++) {
    const child = { tag: 'k' + i, val: i * 0.25, bad: 0 / 0 };
    const parent = {
      d0: i * 1.5,
      d1: -0.0,
      d2: 0 / 0,
      d3: Infinity,
      r0: child,
      r1: 's_' + i,
      r2: null,
      d4: -i * 2.5,
      // Force overflow properties past typical inline slot counts:
      p0: i + 1, p1: i + 2, p2: { z: i * 3 }, p3: 'ov_' + i,
      p4: i * 0.125, p5: { nested: child }, p6: i ^ 0x55
    };
    if ((i & 3) === 0) {
      // Turn every 4th object into dictionary mode via delete
      delete parent.r2;
      parent['dyn_' + i] = { dkey: i * 7 };
    }
    roots.push(parent);
  }

  // Trigger extra nursery churn while keeping roots live
  let churn = 0;
  for (let round = 0; round < 150; round++) {
    const tmp = { a: round * 0.5, b: { c: 'x' + round } };
    churn = (churn + tmp.a + roots[round % roots.length].p2.z) | 0;
  }

  let checksum = churn;
  for (let i = 0; i < roots.length; i++) {
    const o = roots[i];
    checksum += (o.d0 | 0) + o.r0.val + o.p5.nested.tag.length + o.p3.length;
    if ((i & 3) === 0) checksum += o['dyn_' + i].dkey;
    if (Object.is(o.d1, -0)) checksum += 1;
    if (Number.isNaN(o.d2)) checksum += 2;
  }
  return checksum + ':' + roots[17].r1 + ':' + roots[20].p5.nested.tag;
}

console.log(dynamicIntAndNumberSuite());
console.log(gcPlainObjectTraceSuite());
