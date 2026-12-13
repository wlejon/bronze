function matmul(a, b, c, n) {
  for (let i = 0; i < n * n; i++) c[i] = 0;
  for (let i = 0; i < n; i++) {
    const in0 = i * n;
    for (let k = 0; k < n; k++) {
      const aik = a[in0 + k];
      const kn0 = k * n;
      for (let j = 0; j < n; j++) {
        c[in0 + j] += aik * b[kn0 + j];
      }
    }
  }
}

function matmulAccum(a, b, c, n) {
  for (let i = 0; i < n; i++) {
    const in0 = i * n;
    for (let k = 0; k < n; k++) {
      const aik = a[in0 + k];
      const kn0 = k * n;
      for (let j = 0; j < n; j++) {
        c[in0 + j] += aik * b[kn0 + j];
      }
    }
  }
}

function step(src, dst, w, h) {
  for (let y = 1; y < h - 1; y++) {
    const row = y * w;
    for (let x = 1; x < w - 1; x++) {
      const i = row + x;
      dst[i] = 0.2 * (src[i] + src[i - 1] + src[i + 1] + src[i - w] + src[i + w]);
    }
  }
}

function cksum(arr, len) {
  let s = 0;
  for (let i = 0; i < len; i++) s += arr[i] * ((i % 7) + 1);
  return s.toFixed(10);
}

// 1. Disjoint matmul (runs parallel)
{
  const n = 48;
  const a = new Float64Array(n * n), b = new Float64Array(n * n), c = new Float64Array(n * n);
  for (let i = 0; i < n * n; i++) { a[i] = ((i * 13) % 17) * 0.1; b[i] = ((i * 7) % 19) * 0.1; }
  matmul(a, b, c, n);
  console.log("mm_disjoint:" + cksum(c, n * n));
}

// 2. Aliased matmulAccum c === a (non-zero order-sensitive; must fall back to sequential)
{
  const n = 32;
  const a = new Float64Array(n * n), b = new Float64Array(n * n);
  for (let i = 0; i < n * n; i++) { a[i] = ((i * 13) % 17) * 0.01; b[i] = ((i * 7) % 19) * 0.01; }
  matmulAccum(a, b, a, n);
  console.log("mm_alias_ca:" + cksum(a, n * n));
}

// 3. Overlapping subviews shifted by 1 element (non-zero order-sensitive; must fall back to sequential)
{
  const n = 32;
  const buf = new ArrayBuffer((n * n * 2 + 16) * 8);
  const a = new Float64Array(buf, 0, n * n);
  const c = new Float64Array(buf, 8, n * n);
  const b = new Float64Array(buf, (n * n + 8) * 8, n * n);
  for (let i = 0; i < n * n; i++) { a[i] = ((i * 13) % 17) * 0.01; b[i] = ((i * 7) % 19) * 0.01; }
  matmulAccum(a, b, c, n);
  console.log("mm_overlap:" + cksum(c, n * n));
}

// 4. Adjacent non-overlapping subviews of same ArrayBuffer (runs parallel)
{
  const n = 48;
  const buf = new ArrayBuffer((n * n * 3) * 8);
  const a = new Float64Array(buf, 0, n * n);
  const b = new Float64Array(buf, n * n * 8, n * n);
  const c = new Float64Array(buf, n * n * 16, n * n);
  for (let i = 0; i < n * n; i++) { a[i] = ((i * 13) % 17) * 0.1; b[i] = ((i * 7) % 19) * 0.1; }
  matmul(a, b, c, n);
  console.log("mm_adjacent:" + cksum(c, n * n));
}

// 5. Disjoint stencil (runs parallel)
{
  const w = 160, h = 160;
  const src = new Float64Array(w * h), dst = new Float64Array(w * h);
  for (let i = 0; i < w * h; i++) src[i] = ((i * 31) % 97) * 0.01;
  step(src, dst, w, h);
  console.log("st_disjoint:" + cksum(dst, w * h));
}

// 6. In-place stencil src === dst (Gauss-Seidel; must fall back to sequential)
{
  const w = 160, h = 160;
  const a = new Float64Array(w * h);
  for (let i = 0; i < w * h; i++) a[i] = ((i * 31) % 97) * 0.01;
  step(a, a, w, h);
  step(a, a, w, h);
  console.log("st_inplace:" + cksum(a, w * h));
}

// 7. Overlapping stencil subviews shifted by 1 element (must fall back to sequential)
{
  const w = 160, h = 160;
  const buf = new ArrayBuffer((w * h + 16) * 8);
  const src = new Float64Array(buf, 0, w * h);
  const dst = new Float64Array(buf, 8, w * h);
  for (let i = 0; i < w * h; i++) src[i] = ((i * 31) % 97) * 0.01;
  step(src, dst, w, h);
  console.log("st_overlap:" + cksum(dst, w * h));
}

// 8. Tiny edge cases
{
  const a = new Float64Array(4); a[0] = 1; a[1] = 2; a[2] = 3; a[3] = 4;
  const b = new Float64Array(4);
  step(a, b, 2, 2);
  step(a, b, 1, 1);
  console.log("st_tiny:" + cksum(b, 4));
}
