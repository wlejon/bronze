'use strict';

// Wave 45 regression test: short-circuit jump threading when join params are
// only reachable on the `then` arm (pako `longest_match` unrolled pattern),
// post-join mutated vars, and try/catch handler preservation.

// 1. 8-byte unrolled longest_match-style `do { } while (...)` loop
function matchLen(win, s, m) {
  let scan = s;
  let match = m;
  do {
  } while (
    win[++scan] === win[++match] && win[++scan] === win[++match] &&
    win[++scan] === win[++match] && win[++scan] === win[++match] &&
    win[++scan] === win[++match] && win[++scan] === win[++match] &&
    win[++scan] === win[++match] && win[++scan] === win[++match] &&
    scan < 240
  );
  return scan - s;
}

const win = new Uint8Array(256);
for (let i = 0; i < 256; i++) win[i] = (i * 13 + 7) & 0xff;
// Copy slice starting at 100 matching slice at 10 with varied mismatch offsets
for (const off of [1, 2, 3, 5, 8, 12, 19]) {
  const baseA = off * 10;
  const baseB = 128 + off * 10;
  for (let k = 0; k < off; k++) {
    win[baseA + k] = (k + 42) & 0xff;
    win[baseB + k] = (k + 42) & 0xff;
  }
  win[baseA + off] = 0xaa;
  win[baseB + off] = 0x55;
}

let res1 = 0;
for (let k = 0; k < 250; k++) {
  for (const off of [1, 2, 3, 5, 8, 12, 19]) {
    res1 += matchLen(win, off * 10 - 1, 128 + off * 10 - 1);
  }
}

// 2. Short-circuit chain where mutated variables remain live after the join
function shortCircuitMutated(a, b, arr) {
  let idx = 0;
  const ok =
    a > 0 &&
    arr[++idx] === b &&
    arr[++idx] === b + 1 &&
    arr[++idx] === b + 2;
  return (ok ? 1000 : 100) + idx * 7 + arr[idx];
}

const probeArr = [0, 5, 6, 99, 8];
let res2 = 0;
for (let k = 0; k < 200; k++) {
  res2 += shortCircuitMutated(k & 1, 5, probeArr);
  res2 += shortCircuitMutated(1, 5, [0, 5, 6, 7, 8]);
}

// 3. Short-circuit chain inside try/catch with throwing property getter
const trickyObj = {
  _v: 10,
  get boom() {
    this._v++;
    throw new Error('short-circuit throw');
  },
};

function shortCircuitTryCatch(obj, flag1, flag2) {
  let state = 1;
  try {
    const passed =
      (state = 2) > 0 &&
      flag1 &&
      ((state = 3) > 0 && flag2 && obj.boom > 0);
    if (passed) state += 50;
  } catch (e) {
    state = state * 100 + obj._v;
  }
  return state;
}

let res3 = 0;
for (let k = 0; k < 200; k++) {
  res3 += shortCircuitTryCatch(trickyObj, (k & 1) === 0, (k & 3) === 0);
}
res3 += shortCircuitTryCatch(trickyObj, true, true);

console.log(res1, res2, res3);
