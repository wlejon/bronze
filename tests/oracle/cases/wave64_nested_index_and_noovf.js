'use strict';

// Verify nested index int-source closure (`a[i + j - 1]`, `a[i * s + j]`),
// `FactKind::NoOvf` overflow-guarded folding, commutativity on `+` / `*`,
// non-commutativity on `-`, and deopt edge cases (int32 overflow, -0).

function longestMatchWindow(arr, a, b) {
  let acc = 0;
  for (let i = 0; i < 64; i++) {
    const k = (a + i) | 0;
    const m = (b + (i & 7)) | 0;
    const v1 = arr[k + m];
    const v2 = arr[k + m - 1];
    const v3 = arr[(k + m) + 1];
    acc = (acc + (v1 === undefined ? 0 : v1) + (v2 === undefined ? 0 : v2) + (v3 === undefined ? 0 : v3)) | 0;
  }
  return acc;
}

function matrixStride(arr, n, stride) {
  let sum = 0;
  for (let r = 0; r < n; r++) {
    for (let c = 0; c < stride; c++) {
      const idx = r * stride + c;
      sum = (sum + arr[idx] + arr[c + r * stride]) | 0;
    }
  }
  return sum;
}

function addSubMulEdge(a, b, arr) {
  // Exercise `a + b` as int index, then reused via commutative `b + a`,
  // and `a - b` vs non-commutative `b - a`, plus `a * b` (-0 guard!).
  const p = a + b;
  const x = arr[p];
  const y = p >= 0 ? (b + a) : -1;
  const d1 = arr[a - b];
  const d2 = arr[b - a];
  const m = arr[a * b];
  const negZero = a * 0;
  return (x === undefined ? -1 : x) + ':' + y + ':' + (d1 === undefined ? -2 : d1) + ':' +
         (d2 === undefined ? -3 : d2) + ':' + (m === undefined ? -4 : m) + ':' + Object.is(negZero, -0);
}

const win = new Uint8Array(256);
for (let i = 0; i < win.length; i++) win[i] = (i * 13 + 5) & 255;

const mat = new Int32Array(64);
for (let i = 0; i < mat.length; i++) mat[i] = i + 1;

let lmOut = 0;
let msOut = 0;
let edgeWarm = '';
for (let i = 0; i < 120; i++) {
  lmOut = longestMatchWindow(win, 10, 20);
  msOut = matrixStride(mat, 8, 8);
  edgeWarm = addSubMulEdge(4, 2, mat);
}
console.log(lmOut + '|' + msOut + '|' + edgeWarm);

// Post-warmup boundary & overflow cases that MUST trigger exact JS semantics / deopt:
console.log(longestMatchWindow(win, 0x7fffffff - 1, 2));
console.log(addSubMulEdge(0x7fffffff, 1, mat));
console.log(addSubMulEdge(-0x80000000, 1, mat));
console.log(addSubMulEdge(1, -0x80000000, mat));
console.log(addSubMulEdge(-1, 2, mat));
console.log(addSubMulEdge(0x40000000, 2, mat));
