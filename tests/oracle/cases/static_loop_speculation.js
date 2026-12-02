// Standalone AOT static loop speculation regression test:
// 1. TypedArray bitwise + arithmetic loop with single-assigned var helper
// 2. Vec2-like {x, y} object slot loop + module-env aliased Math.sqrt
// 3. BigInt loop in same module (must NOT mis-speculate arithmetic)
// 4. String concatenation loop + valueOf() side-effect deopt preservation

var rotr = (w, s) => ((w << (32 - s)) | (w >>> s)) >>> 0;
var mathSqrt = Math.sqrt;
const BIG_ZERO = BigInt(0);
const BIG_ONE = BigInt(1);

function hashLoop(n) {
  const u8 = new Uint8Array(n);
  const u32 = new Uint32Array(16);
  for (let i = 0; i < n; i++) {
    u8[i] = (i * 13 + 7) & 255;
  }
  let acc = 2166136261 >>> 0;
  for (let i = 0; i < n; i++) {
    const b = u8[i];
    acc = Math.imul(acc ^ b, 16777619) >>> 0;
    u32[i & 15] = rotr(acc ^ u32[i & 15], (i & 7) + 1);
  }
  let sum = 0;
  for (let i = 0; i < 16; i++) sum = (sum + u32[i]) >>> 0;
  return sum;
}

function vecLoop(n) {
  const pts = [];
  for (let i = 0; i < n; i++) {
    pts.push({ x: i * 0.5, y: i * 1.25 });
  }
  let total = 0;
  for (let i = 0; i < pts.length; i++) {
    const p = pts[i];
    p.x = p.x + 1.0;
    p.y = p.y - 0.5;
    total += mathSqrt(p.x * p.x + p.y * p.y);
  }
  return Math.round(total * 100);
}

function bigIntLoop(k) {
  let p = BigInt(k);
  let acc = BIG_ZERO;
  while (p > BIG_ZERO) {
    acc = acc + p * p;
    p = p - BIG_ONE;
  }
  return acc.toString();
}

function stringConcatLoop(n) {
  let out = "";
  for (let i = 0; i < n; i++) {
    out += String.fromCharCode(65 + (i % 4));
  }
  return out;
}

let sideEffects = 0;
function numericThenDeopt(a, b, n) {
  let s = 0;
  for (let i = 0; i < n; i++) {
    s = (s + a * 2 - b) | 0;
  }
  return s;
}

console.log("hash=" + hashLoop(64));
console.log("vec=" + vecLoop(20));
console.log("big=" + bigIntLoop(10));
console.log("str=" + stringConcatLoop(8));
console.log("num=" + numericThenDeopt(5, 2, 10));
const obj = { valueOf() { sideEffects++; return 7; } };
console.log("deopt=" + numericThenDeopt(obj, 1, 3) + " effects=" + sideEffects);
