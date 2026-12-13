function computeAABB(xs, ys, zs, n) {
  let minX = Infinity, maxX = -Infinity;
  let minY = Infinity, maxY = -Infinity;
  let minZ = Infinity, maxZ = -Infinity;
  for (let i = 0; i < n; i++) {
    const x = xs[i], y = ys[i], z = zs[i];
    if (x < minX) minX = x;
    if (x > maxX) maxX = x;
    if (y < minY) minY = y;
    if (y > maxY) maxY = y;
    if (z < minZ) minZ = z;
    if (z > maxZ) maxZ = z;
  }
  return [minX, maxX, minY, maxY, minZ, maxZ];
}

function minF64(arr, n, init) {
  let m = init;
  for (let i = 0; i < n; i++) {
    const v = arr[i];
    if (v < m) m = v;
  }
  return m;
}

function maxF64(arr, n, init) {
  let m = init;
  for (let i = 0; i < n; i++) {
    const v = arr[i];
    if (v > m) m = v;
  }
  return m;
}

function mulOrZeroSmall(a, out) {
  const n = a.length;
  let sum = 0;
  for (let i = 0; i < n; i++) {
    const w = (a[i] * 3) | 0;
    out[i] = w;
    sum = (sum + w) | 0;
  }
  return sum;
}

function mulOrZeroEdgeFactors(arr) {
  const n = arr.length;
  let s1 = 0, s2 = 0, s3 = 0, s4 = 0;
  for (let i = 0; i < n; i++) {
    const v = arr[i];
    s1 = (s1 ^ ((v * -4194304) | 0)) | 0; // exact boundary |k| == 2^22
    s2 = (s2 ^ ((v * 0) | 0)) | 0;        // -0.0 -> +0
    s3 = (s3 ^ ((v * 4194305) | 0)) | 0;  // > 2^22: must keep exact double rounding!
    s4 = (s4 ^ ((v * 5000001) | 0)) | 0;  // > 2^22: must keep exact double rounding!
  }
  return s1 + "," + s2 + "," + s3 + "," + s4;
}

const N = 200000;
const xs = new Float64Array(N), ys = new Float64Array(N), zs = new Float64Array(N);
for (let i = 0; i < N; i++) {
  xs[i] = Math.sin(i * 0.001) * 100.0;
  ys[i] = Math.cos(i * 0.002) * 50.0;
  zs[i] = ((i % 997) - 498) * 0.25;
}
xs[50000] = NaN;
ys[150000] = NaN;
console.log("aabb:" + computeAABB(xs, ys, zs, N).map(v => v.toFixed(6)).join(","));
console.log("aabb_empty:" + computeAABB(xs, ys, zs, 0).join(","));

const zPos = new Float64Array(N); zPos.fill(1.0); zPos[40000] = +0.0; zPos[160000] = -0.0;
const zNeg = new Float64Array(N); zNeg.fill(1.0); zNeg[40000] = -0.0; zNeg[160000] = +0.0;
console.log("min_pos_first:" + Object.is(minF64(zPos, N, Infinity), +0.0));
console.log("min_neg_first:" + Object.is(minF64(zNeg, N, Infinity), -0.0));

const mzPos = new Float64Array(N); mzPos.fill(-1.0); mzPos[40000] = +0.0; mzPos[160000] = -0.0;
const mzNeg = new Float64Array(N); mzNeg.fill(-1.0); mzNeg[40000] = -0.0; mzNeg[160000] = +0.0;
console.log("max_pos_first:" + Object.is(maxF64(mzPos, N, -Infinity), +0.0));
console.log("max_neg_first:" + Object.is(maxF64(mzNeg, N, -Infinity), -0.0));
console.log("min_nan_init:" + Number.isNaN(minF64(xs, N, NaN)));
console.log("min_empty:" + minF64(xs, 0, 42.5));

const ia = new Int32Array(N);
const iout = new Int32Array(N);
for (let i = 0; i < N; i++) ia[i] = (i * 2654435761) | 0;
ia[0] = -2147483648;
ia[1] = 2147483647;
ia[2] = 0;
ia[3] = -1;
console.log("mul3_sum:" + mulOrZeroSmall(ia, iout) + ":" + iout[0] + ":" + iout[1] + ":" + iout[2] + ":" + iout[3]);
console.log("mul_edges:" + mulOrZeroEdgeFactors(ia));
