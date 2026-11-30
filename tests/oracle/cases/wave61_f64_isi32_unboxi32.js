'use strict';

// Verify native f64 IsI32/UnboxI32 and fact-driven ToInt32 -> UnboxI32 across
// hot slot increments, typed-array indexing, bitwise ops, and corner doubles.
function runTypedSlotLoop(n) {
  const buf = new Uint8Array(64);
  const state = { next: 0.0, bits: 0.0, acc: 0 };
  for (let k = 0; k < n; k++) {
    const p = state.next;
    state.next = p + 1;
    buf[(p + 0) & 63] = (k * 3 + 1) & 255;
    buf[(state.next) & 63] = (k ^ 0x5a) & 255;
    state.bits = ((state.bits >>> 1) ^ (p | 0)) >>> 0;
    state.acc = (state.acc + buf[p & 63] + (state.bits | 0)) | 0;
  }
  return state.next + ':' + state.bits + ':' + state.acc + ':' + buf[7] + ':' + buf[31];
}

function edgeDoubleToIntAndIndex(vals) {
  const arr = new Int32Array([10, 20, 30, 40]);
  const s = { idx: 0.0, sum: 0 };
  const out = [];
  for (let i = 0; i < vals.length; i++) {
    s.idx = vals[i];
    const x = s.idx;
    const hit = x >= 0 && x < arr.length ? arr[x] : -1;
    const ti = x | 0;
    const sh = (x + 0.0) >>> 0;
    s.sum = (s.sum + ti + hit) | 0;
    out.push(hit + ':' + ti + ':' + sh + ':' + Object.is(x, -0));
  }
  return s.sum + '|' + out.join(',');
}

// Warm up on int32-valued doubles first, then transition through corner doubles.
let warm = '';
for (let r = 0; r < 60; r++) {
  warm = runTypedSlotLoop(80);
}
console.log(warm);

const hotCornerPrefix = [0, 1, 2, 3, 0, 1, 2, 3];
let eWarm = '';
for (let r = 0; r < 80; r++) {
  eWarm = edgeDoubleToIntAndIndex(hotCornerPrefix);
}
console.log(eWarm);

const corners = [
  0.0, -0.0, 1.0, 2.0, 3.0, 2147483647, -2147483648,
  2147483648, -2147483649, 1.5, -1.5, NaN, Infinity, -Infinity
];
console.log(edgeDoubleToIntAndIndex(corners));
