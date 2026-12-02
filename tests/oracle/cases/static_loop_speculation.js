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

// 5. >10-field ES5 constructor + >10-field object literal exercising overflow & 3-slot chains
function WideBody(i) {
  this.f0 = i;
  this.f1 = i + 1;
  this.f2 = i + 2;
  this.f3 = i + 3;
  this.f4 = i + 4;
  this.f5 = i + 5;
  this.f6 = i + 6;
  this.f7 = i + 7;
  this.f8 = i + 8;
  this.f9 = i + 9;
  this.f10 = i + 10;
  this.f11 = i + 11;
}

function wideLoop(n) {
  const items = [];
  for (let i = 0; i < n; i++) {
    if ((i & 1) === 0) {
      items.push(new WideBody(i));
    } else {
      items.push({
        tag: "lit",
        f0: i, f1: i + 1, f2: i + 2, f3: i + 3, f4: i + 4, f5: i + 5,
        f6: i + 6, f7: i + 7, f8: i + 8, f9: i + 9, f10: i + 10, f11: i + 11
      });
    }
  }
  let acc = 0;
  for (let i = 0; i < items.length; i++) {
    const it = items[i];
    it.f10 = it.f10 + it.f11;
    acc += it.f0 + it.f5 + it.f10;
  }
  return acc;
}
console.log("wide=" + wideLoop(20));

// 6. Module-env TypedArray constructor alias + .subarray() + bool-arg helper (fflate pattern)
var U8Alias = Uint8Array;
var U16Alias = Uint16Array;
function writeBitHelper(dst, pos, val) {
  var o = pos / 8 | 0;
  dst[o] |= val << (pos & 7);
}
function aliasSubarrayLoop(n, finalFlag) {
  var buf = new U8Alias(n + 8);
  var view = buf.subarray(4);
  var freq = new U16Alias(16);
  var p = 0;
  writeBitHelper(view, p++, finalFlag);
  for (var i = 0; i < n; i++) {
    writeBitHelper(view, p, (i & 3));
    p += 2;
    freq[i & 15] += view[i & 7];
  }
  var sum = 0;
  for (var i = 0; i < 16; i++) sum += freq[i];
  return sum;
}
console.log("alias=" + aliasSubarrayLoop(32, true) + "," + aliasSubarrayLoop(32, false));

// 7. Non-loop wrapper propagating TypedArray arg + lazy state-object TypedArray phi (fflate dflt pattern)
function lazyKernel(src, st) {
  var prev = st.p || new U16Alias(64);
  var sum = 0;
  for (var i = 0; i < src.length; i++) {
    prev[i & 63] = (prev[i & 63] + src[i]) & 65535;
    sum = (sum + prev[i & 63]) | 0;
  }
  st.p = prev;
  return sum;
}
function nonLoopEntry(len) {
  var input = new U8Alias(len);
  for (var i = 0; i < len; i++) input[i] = (i * 7 + 3) & 255;
  var st = {};
  return lazyKernel(input, st) + lazyKernel(input, st);
}
function pureWrapper(src) {
  return lazyKernel(src, {});
}
function runWrapper() {
  var b = new U8Alias(32);
  for (var i = 0; i < 32; i++) b[i] = i + 1;
  return pureWrapper(b) + nonLoopEntry(48);
}
console.log("wrap=" + runWrapper());

// 8. TransformVec2-style small helper called inside loop
function xformVec(out, xf, v) {
  var nx = xf.q.c * v.x - xf.q.s * v.y + xf.p.x;
  var ny = xf.q.s * v.x + xf.q.c * v.y + xf.p.y;
  out.x = nx;
  out.y = ny;
  return out;
}
function runXform(n) {
  var xf = { p: { x: 1.5, y: -2.0 }, q: { c: 0.8, s: 0.6 } };
  var v = { x: 1.0, y: 0.5 };
  var out = { x: 0.0, y: 0.0 };
  var sum = 0;
  for (var i = 0; i < n; i++) {
    xformVec(out, xf, v);
    v.x = out.x * 0.5;
    v.y = out.y * 0.5;
    sum += out.x + out.y;
  }
  return Math.round(sum * 1000);
}
console.log("xform=" + runXform(25));

// 9. Local closure capturing TypedArray + int shifts from outer env (fflate dflt/hsh pattern)
function closureHashKernel(dat, mask, s1, s2) {
  var hsh = function(i) {
    return (dat[i] ^ (dat[i + 1] << s1) ^ (dat[i + 2] << s2)) & mask;
  };
  var acc = 0;
  for (var i = 0; i + 2 < dat.length; i++) {
    acc = (acc + hsh(i)) | 0;
  }
  return acc;
}
function closureHashWrap1(src) {
  return closureHashKernel(src, 255, 3, 6);
}
function closureHashWrap2(n) {
  var b = new U8Alias(n);
  for (var i = 0; i < n; i++) b[i] = (i * 19 + 5) & 255;
  return closureHashWrap1(b);
}
console.log("chash=" + closureHashWrap2(64));
