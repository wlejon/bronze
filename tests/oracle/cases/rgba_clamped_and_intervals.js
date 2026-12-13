// Oracle test for:
// 1. Step-4 RGBA Uint8ClampedArray loops + integer [0,255] clamping edge cases
// 2. Float64 Uint8ClampedArray tie-to-even / NaN / Inf edge cases & 2D RGBA blur
// 3. Constant-index TypedArray PropGet numeric tags (matrix-vector stride-3 transform)
// 4. Narrow integer interval overflow proofs + strict -0 multiplication soundness
// 5. Native Atomics.pause() + non-integral TypeError fallback

function rgbaGrayscale(src, dst, nPixels) {
  const len = nPixels * 4;
  for (let i = 0; i < len; i += 4) {
    const r = src[i];
    const g = src[i + 1];
    const b = src[i + 2];
    const y = (r * 77 + g * 150 + b * 29) >> 8;
    dst[i] = y;
    dst[i + 1] = y;
    dst[i + 2] = y;
    dst[i + 3] = src[i + 3];
  }
  return dst[0] + dst[len - 4] * 1000 + dst[len - 1];
}

function clampI32Edge(dst, vals) {
  for (let i = 0; i < vals.length; i++) {
    dst[i] = vals[i] | 0;
  }
  return Array.from(dst.subarray(0, vals.length)).join(",");
}

function clampF64Edge(dst, vals) {
  for (let i = 0; i < vals.length; i++) {
    dst[i] = vals[i];
  }
  return Array.from(dst.subarray(0, vals.length)).join(",");
}

function boxBlur2D(src, dst, w, h) {
  for (let y = 1; y < h - 1; y++) {
    for (let x = 1; x < w - 1; x++) {
      const p = (y * w + x) * 4;
      const up = p - w * 4;
      const dn = p + w * 4;
      dst[p]     = (src[up]     + src[dn]     + src[p - 4] + src[p + 4] + src[p]) * 0.2;
      dst[p + 1] = (src[up + 1] + src[dn + 1] + src[p - 3] + src[p + 5] + src[p + 1]) * 0.2;
      dst[p + 2] = (src[up + 2] + src[dn + 2] + src[p - 2] + src[p + 6] + src[p + 2]) * 0.2;
      dst[p + 3] = 255;
    }
  }
  let sum = 0;
  for (let i = 0; i < dst.length; i++) sum = (sum + dst[i]) | 0;
  return sum;
}

function transformVertices(src, dst, m, count) {
  const m0 = m[0], m1 = m[1], m2 = m[2], m3 = m[3];
  const m4 = m[4], m5 = m[5], m6 = m[6], m7 = m[7];
  const m8 = m[8], m9 = m[9], m10 = m[10], m11 = m[11];
  for (let i = 0; i < count; i++) {
    const o = i * 3;
    const x = src[o], y = src[o + 1], z = src[o + 2];
    dst[o]     = m0 * x + m1 * y + m2 * z + m3;
    dst[o + 1] = m4 * x + m5 * y + m6 * z + m7;
    dst[o + 2] = m8 * x + m9 * y + m10 * z + m11;
  }
  return dst[(count - 1) * 3].toFixed(4) + "," + dst[(count - 1) * 3 + 1].toFixed(4) + "," + dst[(count - 1) * 3 + 2].toFixed(4);
}

// Soundness check: 0 * negative MUST still produce -0 (not folded away by MulWouldOvf).
function signedByteNegZero(a) {
  let negZeros = 0;
  for (let i = 0; i < a.length; i++) {
    const p = a[i] * -3;
    if (Object.is(p, -0)) negZeros++;
  }
  return negZeros;
}

function pauseHot(n) {
  let undefs = 0;
  for (let i = 0; i < n; i++) {
    if (Atomics.pause() === undefined) undefs++;
  }
  return undefs;
}

// 1. RGBA grayscale
const nPix = 4096;
const gSrc = new Uint8ClampedArray(nPix * 4);
const gDst = new Uint8ClampedArray(nPix * 4);
for (let i = 0; i < gSrc.length; i++) gSrc[i] = (i * 13 + 7) & 255;
console.log("rgba-gray:", rgbaGrayscale(gSrc, gDst, nPix));

// 2. Integer & float Uint8ClampedArray clamping edge cases
const cDst = new Uint8ClampedArray(16);
const iVals = new Int32Array([-2147483648, -1000, -1, 0, 1, 127, 255, 256, 100000, 2147483647]);
console.log("clamp-i32:", clampI32Edge(cDst, iVals));
const fVals = new Float64Array([-Infinity, -0.5, -0.0, 0.0, 0.5, 1.5, 2.5, 3.5, 254.5, 255.5, NaN, Infinity]);
console.log("clamp-f64:", clampF64Edge(cDst, fVals));

// 3. 2D RGBA box blur (64x64)
const W = 64, H = 64;
const bSrc = new Uint8ClampedArray(W * H * 4);
const bDst = new Uint8ClampedArray(W * H * 4);
for (let i = 0; i < bSrc.length; i++) bSrc[i] = (i * 29 + 3) & 255;
console.log("boxblur:", boxBlur2D(bSrc, bDst, W, H));

// 4. Vertex transform (AoS Float32Array stride-3 + constant-index PropGet m[0..11])
const vc = 2048;
const vSrc = new Float32Array(vc * 3);
const vDst = new Float32Array(vc * 3);
for (let i = 0; i < vSrc.length; i++) vSrc[i] = ((i % 97) - 48) * 0.25;
const mat = new Float32Array([1, 0.5, -0.25, 3.5, -0.5, 1, 0.25, -4.25, 0.25, -0.25, 1, 5.75]);
console.log("verts:", transformVertices(vSrc, vDst, mat, vc));

// 5. Strict -0 multiplication soundness on Int8Array
const s8 = new Int8Array(64);
for (let i = 0; i < s8.length; i++) s8[i] = (i % 4 === 0) ? 0 : (i % 7) - 3;
console.log("neg-zero:", signedByteNegZero(s8));

// 6. Native Atomics.pause() + edge fallback
console.log("pause-hot:", pauseHot(1000));
let pauseErr = "none";
try { Atomics.pause(1.5); } catch (e) { pauseErr = e.name; }
console.log("pause-err:", pauseErr);
