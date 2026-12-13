function minInt32(arr, n, init) {
  let m = init | 0;
  for (let i = 0; i < n; i++) {
    const v = arr[i];
    if (v < m) m = v;
  }
  return m;
}

function maxInt32(arr, n, init) {
  let m = init | 0;
  for (let i = 0; i < n; i++) {
    const v = arr[i];
    if (v > m) m = v;
  }
  return m;
}

function xorInt32(arr, n, init) {
  let x = init | 0;
  for (let i = 0; i < n; i++) {
    x = (x ^ arr[i]) | 0;
  }
  return x;
}

function orInt32(arr, n, init) {
  let x = init | 0;
  for (let i = 0; i < n; i++) {
    x = (x | arr[i]) | 0;
  }
  return x;
}

function andInt32(arr, n, init) {
  let x = init | 0;
  for (let i = 0; i < n; i++) {
    x = (x & arr[i]) | 0;
  }
  return x;
}

function countNonZeroInclusive(arr, last, init) {
  let c = init;
  for (let i = 0; i <= last; i++) {
    if (arr[i] !== 0) c++;
  }
  return c;
}

const N = 200000;
const arr = new Int32Array(N);
for (let i = 0; i < N; i++) {
  arr[i] = (((i * 1103515245 + 12345) | 0) >> 8) - 50000;
}
const maskArr = new Int32Array(N);
for (let i = 0; i < N; i++) maskArr[i] = -1 ^ (1 << (i & 7));

console.log("min_all:" + minInt32(arr, N, 1000000));
console.log("min_empty:" + minInt32(arr, 0, 42));
console.log("max_all:" + maxInt32(arr, N, -100000000));
console.log("max_empty:" + maxInt32(arr, 0, -7));
console.log("xor_all:" + xorInt32(arr, N, 0x13579));
console.log("xor_empty:" + xorInt32(arr, 0, 0x13579));
console.log("or_all:" + orInt32(arr, N, 0));
console.log("and_all:" + andInt32(maskArr, N, -1));
console.log("cnt_fit:" + countNonZeroInclusive(arr, N - 1, 0));
console.log("cnt_empty:" + countNonZeroInclusive(arr, -1, 17));
// Genuine INT32_MAX overflow on conditional count++: must fall back to slow loop
console.log("cnt_ovf:" + countNonZeroInclusive(arr, N - 1, 2147400000));
