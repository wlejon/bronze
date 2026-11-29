"use strict";

// Tests modular bitwise overflow elision (`a + b | 0`, `a - b | 0`, `a + b >>> 0`)
// on int32 boundary wraparound, plus non-modular chained overflow-checked arith fusion.

function modWrap(a, b) {
  let acc = 0;
  for (let i = 0; i < 60; i++) {
    const x = (a + b) | 0;
    const y = (a - b) | 0;
    const z = (a + b) >>> 0;
    const w = (a + 123456) & 255;
    acc = (acc + x - y + (z & 0x7fffffff) + w) | 0;
    a = (a + 0x10000001) | 0;
    b = (b - 0x01000003) | 0;
  }
  return acc;
}

// Non-modular: MUST still deopt & compute exact float when int32 overflows.
function nonModOvf(start, step, n) {
  let s = start;
  for (let i = 0; i < n; i++) {
    const t = s + 1;
    const u = s - 2;
    s = s + step;
    if (t < u) s += 0.5;
  }
  return s;
}

const r1 = modWrap(0x7fffffff | 0, 1);
const r2 = modWrap(0x80000000 | 0, -5);
const r3 = nonModOvf(2147483640, 1, 20);
const r4 = nonModOvf(-2147483640, -2, 20);
console.log([r1, r2, r3, r4].join("|"));
