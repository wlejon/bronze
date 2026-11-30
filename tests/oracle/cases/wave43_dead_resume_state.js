'use strict';

// Wave 43 regression test: dead-value-aware liveness for resume.points
// (hoisted JS `var`s & dead block-param cycles must not fail Brass
// verify_guard_resume_state or corrupt mid-loop / resume.call / catch resumes).

// 1. Hot loop with many hoisted `var`s declared/overwritten inside the loop,
// plus a variable read at the tail and overwritten next iteration, with a
// late deopt mid-loop and at loop entry.
function deadVarsLoop(arr, flagOrVal) {
  var acc = 0;
  for (var i = 0; i < arr.length; i++) {
    var t0, t1, t2, t3, t4, t5;
    t0 = arr[i];
    t1 = t0 + 1;
    t2 = t1 * 2;
    t3 = t2 ^ 0x55;
    t4 = t3 & 0xff;
    t5 = t4 + (flagOrVal === undefined ? 3 : flagOrVal.x);
    acc = (acc + t5) | 0;
  }
  return acc;
}

const data = new Int32Array([10, 20, 30, 40, 50, 60, 70, 80]);
let res1 = 0;
for (let k = 0; k < 250; k++) res1 = (res1 + deadVarsLoop(data, undefined)) | 0;
// Trigger deopt mid-loop with an object carrying `.x`
const res1Deopt = deadVarsLoop(data, { x: 1.5 });
// Also trigger loop-entry deopt when `arr` becomes a plain array
const res1ArrDeopt = deadVarsLoop([1, 2, 3], { x: 7 });

// 2. Inlined helper with hoisted dead `var`s inside a loop triggering `resume.call` deopt.
function helperWithDeadVars(n, mode) {
  var a, b, c, d;
  var total = 0;
  for (var j = 0; j < n; j++) {
    a = j + 1;
    b = a * 3;
    c = b - j;
    d = mode === 0 ? c : mode.val + c;
    total += d;
  }
  return total;
}

function callHelper(n, mode) {
  let s = 0;
  for (let r = 0; r < 5; r++) {
    s += helperWithDeadVars(n, mode);
  }
  return s;
}

let res2 = 0;
for (let k = 0; k < 200; k++) res2 += callHelper(8, 0);
const res2Deopt = callHelper(8, { val: 4.5 });

// 3. Exception-handler liveness inside try/catch with hoisted dead var alongside live catch var.
function tryCatchLoop(n, throwAt) {
  var saved = 42;
  var total = 0;
  try {
    for (var i = 0; i < n; i++) {
      var deadA, deadB;
      deadA = i * 2;
      deadB = deadA + 1;
      saved = (saved + (deadB & 7)) | 0;
      if (i === throwAt) throw new Error('boom');
      total = (total + deadB) | 0;
    }
  } catch (e) {
    total = (total + saved * 10) | 0;
  }
  return total;
}

let res3 = 0;
for (let k = 0; k < 200; k++) res3 = (res3 + tryCatchLoop(6, -1)) | 0;
const res3Throw = tryCatchLoop(6, 3);

console.log(res1, res1Deopt, res1ArrDeopt, res2, res2Deopt, res3, res3Throw);
