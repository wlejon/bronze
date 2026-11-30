'use strict';

// 1. High-register-pressure nested loop carrying 20+ mixed i32, f64, and GC object
// values with pass-through paths and rare-branch mutations (mirrors longest_match).
function highPressureNested(n) {
  let o0 = { v: 1 }, o1 = { v: 2 }, o2 = { v: 3 }, o3 = { v: 4 };
  let o4 = { v: 5 }, o5 = { v: 6 }, o6 = { v: 7 }, o7 = { v: 8 };
  let i0 = 11, i1 = 22, i2 = 33, i3 = 44, i4 = 55, i5 = 66, i6 = 77, i7 = 88;
  let f0 = 0.25, f1 = 1.5, f2 = 2.75, f3 = 3.125, f4 = -0.5, f5 = 4.5;
  const arr = new Uint8Array(64);
  for (let k = 0; k < arr.length; k++) arr[k] = (k * 17 + 3) & 255;

  let acc = 0;
  for (let outer = 0; outer < n; outer++) {
    let cur = outer;
    for (let inner = 0; inner < 12; inner++) {
      const idx = (cur + inner * 3 + i0 + i1) & 63;
      const b = arr[idx];
      if ((b & 15) === 7) {
        // Rare path mutates subset while pass-throughs dominate inner edge
        i2 = (i2 + b) | 0;
        f1 = f1 + 0.125;
        o3 = { v: (o3.v + inner) | 0 };
        break;
      }
      if ((b & 7) === 3) {
        i5 = (i5 ^ b) | 0;
        f3 = f3 * 0.5 + 1.0;
        o6 = { v: (o6.v ^ b) | 0 };
      }
      cur = (cur + b + 1) & 255;
      acc = (acc + o0.v + o1.v + o2.v + o3.v + o4.v + o5.v + o6.v + o7.v + i0 + i3 + i4 + i6 + i7) | 0;
      f0 = f0 + 0.0625;
    }
    i1 = (i1 + 3) | 0;
    f2 = f2 + f4 * 0.25;
    o0 = { v: (o0.v + 1) & 1023 };
  }
  return [
    acc, o0.v, o1.v, o2.v, o3.v, o4.v, o5.v, o6.v, o7.v,
    i0, i1, i2, i3, i4, i5, i6, i7,
    f0, f1, f2, f3, f4, f5
  ].join(',');
}

// 2. Parallel swaps inside heavily spilled loop — MUST preserve swap semantics
// and NEVER mis-coalesce cyclic ParallelCopy destinations/sources onto one slot.
function spilledParallelSwaps(iters) {
  let a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8;
  let x = 1.5, y = 2.5, z = 3.5, w = 4.5;
  let objA = { k: 10 }, objB = { k: 20 }, objC = { k: 30 }, objD = { k: 40 };
  let sum = 0;

  for (let i = 0; i < iters; i++) {
    // Force register pressure + GC safepoint inside the loop
    const probe = { tag: i & 7 };
    sum = (sum + probe.tag + objA.k - objD.k) | 0;
    if ((i & 3) !== 0) {
      // 3-cycle + 2-cycle + 4-cycle simultaneously across spilled values
      const t1 = a; a = b; b = c; c = t1;
      const t2 = d; d = e; e = t2;
      const t3 = f; f = g; g = h; h = t3;
      const tx = x; x = y; y = z; z = w; w = tx;
      const to = objA; objA = objB; objB = objC; objC = objD; objD = to;
    } else {
      // Reverse rotation on branch so multiple back-edges carry conflicting permutations
      const t1 = c; c = b; b = a; a = t1;
      const t2 = h; h = g; g = f; f = t2;
      objB = { k: (objB.k + 1) & 255 };
    }
  }
  return [sum, a, b, c, d, e, f, g, h, x, y, z, w, objA.k, objB.k, objC.k, objD.k].join(',');
}

// 3. Helper call inside high-pressure loop exercising callee/caller spill & GC maps.
function stepHelper(o, delta) {
  const fresh = { m: (o.m + delta) & 4095 };
  return fresh;
}

function spilledWithCalls(iters) {
  let s0 = { m: 1 }, s1 = { m: 2 }, s2 = { m: 3 }, s3 = { m: 4 };
  let s4 = { m: 5 }, s5 = { m: 6 }, s6 = { m: 7 }, s7 = { m: 8 };
  let k0 = 101, k1 = 102, k2 = 103, k3 = 104, k4 = 105, k5 = 106, k6 = 107, k7 = 108;
  let total = 0;
  for (let i = 0; i < iters; i++) {
    if ((i % 5) === 0) {
      s0 = stepHelper(s0, k0);
      s4 = stepHelper(s4, k4);
    }
    if ((i & 3) === 2) {
      k2 = (k2 + s2.m) & 65535;
      k6 = (k6 ^ s6.m) & 65535;
    }
    total = (total + s0.m + s1.m + s2.m + s3.m + s4.m + s5.m + s6.m + s7.m + k0 + k1 + k3 + k5 + k7) | 0;
  }
  return [total, s0.m, s4.m, k2, k6].join(',');
}

console.log('nested=' + highPressureNested(80));
console.log('swaps=' + spilledParallelSwaps(120));
console.log('calls=' + spilledWithCalls(100));
