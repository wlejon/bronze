function trigMap(a, b, out) {
  const n = a.length;
  for (let i = 0; i < n; i++) {
    out[i] = Math.sin(a[i]) * Math.cos(b[i]) + Math.exp(-a[i] * 0.1);
  }
}

function stats4(arr, n, initSum, initMin, initMax, initXor) {
  let sum = initSum | 0;
  let mn = initMin | 0;
  let mx = initMax | 0;
  let xr = initXor | 0;
  for (let i = 0; i < n; i++) {
    const v = arr[i];
    sum = (sum + v) | 0;
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    xr = (xr ^ v) | 0;
  }
  return sum + "," + mn + "," + mx + "," + xr;
}

function transformAndStats(a, out) {
  const n = a.length;
  let sum = 0, mn = 2147483647, mx = -2147483648, pos = 0;
  for (let i = 0; i < n; i++) {
    const v = a[i];
    out[i] = Math.imul(v, 3);
    sum = (sum + v) | 0;
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    if (v > 0) pos = (pos + 1) | 0;
  }
  return sum + "," + mn + "," + mx + "," + pos;
}

const N = 200000;
const fa = new Float64Array(N);
const fb = new Float64Array(N);
const fout = new Float64Array(N);
for (let i = 0; i < N; i++) {
  fa[i] = i * 0.0001;
  fb[i] = i * 0.0002;
}
trigMap(fa, fb, fout);
let fsum = 0;
for (let i = 0; i < N; i += 1009) fsum += fout[i];
console.log("trig_disjoint:" + fsum.toFixed(10));

// Aliased (out === a): runtime alias guard must fall back to sequential cleanly.
const faAlias = new Float64Array(fa);
trigMap(faAlias, fb, faAlias);
let maxDiff = 0;
for (let i = 0; i < N; i++) {
  const d = Math.abs(faAlias[i] - fout[i]);
  if (d > maxDiff) maxDiff = d;
}
console.log("trig_alias_diff:" + maxDiff);

const ia = new Int32Array(N);
const iout = new Int32Array(N);
for (let i = 0; i < N; i++) {
  ia[i] = (((i * 2654435761) | 0) >> 12);
}
console.log("stats4_full:" + stats4(ia, N, 17, 1000000, -1000000, 0x13579));
console.log("stats4_empty:" + stats4(ia, 0, 17, 42, -7, 0x13579));

console.log("combo_disjoint:" + transformAndStats(ia, iout) + ":" + iout[0] + ":" + iout[N - 1]);
console.log("combo_empty:" + transformAndStats(new Int32Array(0), new Int32Array(0)));

const iaAlias = new Int32Array(ia);
console.log("combo_alias:" + transformAndStats(iaAlias, iaAlias) + ":" + iaAlias[0] + ":" + iaAlias[N - 1]);
