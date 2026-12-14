// Aliasing TypedArray views over the same ArrayBuffer.
//
// Two distinct TypedArray objects can still alias in memory through a shared
// ArrayBuffer, with different element widths (Float64Array[0] vs Uint32Array[1])
// or different byte offsets (a[1] vs a.subarray(1)[0]). Redundancy/LICM passes
// must not hoist a load from one view across a store to an aliasing view, even
// when their element indices differ or the view objects are proven distinct.

const F64 = new Float64Array(1);
const F64U = new Uint32Array(F64.buffer);

function hashLoop(vals) {
  let lo = 0, hi = 0;
  for (let i = 0; i < vals.length; i++) {
    F64[0] = vals[i];
    lo = (Math.imul(lo ^ F64U[0], 16777619)) | 0;
    hi = (Math.imul(hi ^ F64U[1], 16777619)) | 0;
  }
  return ((lo >>> 0).toString(16) + ':' + (hi >>> 0).toString(16));
}

function subarrayLoop(n) {
  const a = new Uint32Array(4);
  const sub = a.subarray(1);
  let acc = 0;
  for (let i = 0; i < n; i++) {
    a[1] = (i * 2654435761) >>> 0;
    acc = (acc + sub[0]) >>> 0;
    sub[1] = (i * 1597334677) >>> 0;
    acc = (acc ^ a[2]) >>> 0;
  }
  return acc;
}

function byteViewLoop(n) {
  const f = new Float32Array(2);
  const b = new Uint8Array(f.buffer);
  let acc = 0;
  for (let i = 0; i < n; i++) {
    f[0] = i * 0.25 + 1.0;
    acc = (acc + b[3] + b[2] * 3) | 0;
  }
  return acc;
}

const vals = [];
for (let i = 0; i < 64; i++) vals.push(i * 1.375 - 12.5);
console.log(hashLoop(vals));
console.log(subarrayLoop(128));
console.log(byteViewLoop(128));
