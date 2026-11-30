'use strict';

// Wave 42 regression test: basic-block coalescing (`mergeBlocks`) across
// folded branches/guards enabling DSE, exception handler boundaries, and loops.

function updateScratch(v, a, b, cond) {
  v.x = a;
  if (cond || true) {
    v.x = a + b;
  }
  v.y = b * 2;
  v.x = v.x + 1;
  return v.x + v.y;
}

const vec = { x: 0, y: 0 };
let sum1 = 0;
for (let i = 0; i < 300; i++) {
  sum1 += updateScratch(vec, i, i & 15, (i & 1) === 0);
}

// Handler boundary check: stores before a throwing call must remain visible to catch.
function maybeThrow(flag, obj) {
  obj.state = 10;
  if (flag) {
    throw new Error('boom');
  }
  obj.state = 20;
  return obj.state;
}

function handlerBoundary(limit) {
  const obj = { state: 0 };
  let acc = 0;
  for (let i = 0; i < limit; i++) {
    obj.state = 1;
    try {
      acc += maybeThrow((i & 7) === 7, obj);
    } catch (e) {
      acc += obj.state + 100;
    }
    acc += obj.state;
  }
  return acc;
}
const sum2 = handlerBoundary(250);

// Nested loops with early break/continue and late type change (fallback/deopt path).
function nestedSum(rows, extra) {
  let total = 0;
  for (let i = 0; i < rows.length; i++) {
    const row = rows[i];
    if (i === 9999) continue;
    for (let j = 0; j < row.length; j++) {
      const val = row[j];
      if (val < 0) break;
      total += val + extra;
    }
  }
  return total;
}

const grid = [];
for (let i = 0; i < 16; i++) {
  const row = [];
  for (let j = 0; j < 8; j++) row.push(j === 6 && (i & 3) === 3 ? -1 : i + j);
  grid.push(row);
}
let sum3 = 0;
for (let k = 0; k < 200; k++) {
  sum3 += nestedSum(grid, k & 3);
}
// Trigger fallback path with non-integer extra
const sum3Fallback = nestedSum(grid, 0.5);

// 4. Uint32Array word decode with bit-31 set + late exit preserving exact unsigned f64 semantics.
function decodeU32Words(u32, extraArg) {
  let acc = 0;
  for (let i = 0; i < u32.length; i++) {
    const w = u32[i];
    const lo = w & 0x7f;
    const hi = w >>> 7;
    if (extraArg !== undefined) {
      acc += w + extraArg;
    }
    acc = (acc + lo + hi) | 0;
  }
  return acc;
}
const u32Words = new Uint32Array([0x80000005, 0xffffffff, 0x12345678, 0x00000001]);
let sum4 = 0;
for (let k = 0; k < 250; k++) {
  sum4 = (sum4 + decodeU32Words(u32Words, undefined)) | 0;
}
const sum4Fallback = decodeU32Words(u32Words, 1);

console.log(sum1, vec.x, vec.y, sum2, sum3, sum3Fallback, sum4, sum4Fallback);
