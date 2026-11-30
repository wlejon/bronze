'use strict';

// Wave 41 regression test: TypedArray.length, String.length, ToInt32(UShr(x, 0)),
// and PGO/deopt safety (own length override, prototype getter patch, non-string/view args).

// 1. TypedArray.length hot loop + fnv1a-style >>> 0 / Math.imul + fallback tests.
function fnv1aTyped(buf, seed) {
  let h = (seed === undefined ? 0x811c9dc5 : seed) >>> 0;
  for (let i = 0; i < buf.length; i++) {
    h ^= buf[i];
    h = Math.imul(h, 0x01000193) >>> 0;
  }
  return h >>> 0;
}

const u8 = new Uint8Array(64);
for (let i = 0; i < u8.length; i++) u8[i] = (i * 17 + 3) & 0xff;
const i32 = new Int32Array([10, 20, -3, 400, 55]);
const f32 = new Float32Array([1.5, 2.5, 3.5, 4.5]);

let typedAcc = 0;
for (let k = 0; k < 200; k++) {
  typedAcc = (typedAcc + fnv1aTyped(u8, k)) >>> 0;
  typedAcc = (typedAcc + fnv1aTyped(i32, k)) >>> 0;
}

function sumAnyViewLength(v) {
  let s = 0;
  for (let i = 0; i < v.length; i++) s += v[i];
  return s;
}
let anyViewAcc = 0;
for (let k = 0; k < 150; k++) {
  anyViewAcc += sumAnyViewLength(u8) + sumAnyViewLength(i32) + sumAnyViewLength(f32);
}

// Fallback when passing a plain Array or plain {length} object:
const viewFallbackArr = sumAnyViewLength([1, 2, 3, 4]);
const viewFallbackObj = sumAnyViewLength({ length: 3, 0: 7, 1: 8, 2: 9 });

// Own property shadowing `length` on a TypedArray instance (tests kTypedArrayPristineLength):
function readTaLength(v) {
  let acc = 0;
  for (let i = 0; i < 10; i++) acc += v.length;
  return acc;
}
const shadowTa = new Uint8Array([4, 5, 6]);
let shadowBefore = 0;
for (let i = 0; i < 120; i++) shadowBefore += readTaLength(shadowTa);
Object.defineProperty(shadowTa, 'length', { value: 99 });
const shadowAfter = readTaLength(shadowTa);

// Prototype getter override on %TypedArray%.prototype (tests prototype epoch check):
function readProtoTaLen(v) {
  let acc = 0;
  for (let i = 0; i < 8; i++) acc += v.length;
  return acc;
}
const protoTa = new Int16Array([1, 2, 3, 4, 5]);
let protoBefore = 0;
for (let i = 0; i < 120; i++) protoBefore += readProtoTaLen(protoTa);
const TypedArrayProto = Object.getPrototypeOf(Int16Array.prototype);
const origLenDesc = Object.getOwnPropertyDescriptor(TypedArrayProto, 'length');
Object.defineProperty(TypedArrayProto, 'length', {
  configurable: true,
  get() { return 777; },
});
const protoAfter = readProtoTaLen(protoTa);
Object.defineProperty(TypedArrayProto, 'length', origLenDesc);
const protoRestored = readProtoTaLen(protoTa);

// 2. String.length hot loops (ASCII + UTF-16 surrogate pairs) + fallback tests.
function sumCharCodes(s) {
  let sum = 0;
  for (let i = 0; i < s.length; i++) {
    sum = (sum + s.charCodeAt(i)) | 0;
  }
  return sum;
}
let strAcc = 0;
const ascii = 'hello bronze + brass!';
const astral = 'a\uD83D\uDE80b\u00E9c';
for (let i = 0; i < 200; i++) {
  strAcc += sumCharCodes(ascii) + sumCharCodes(astral) + ('' + i).length;
}
const strFallbackObj = sumCharCodes({ length: 3, charCodeAt(i) { return 65 + i; } });
const boxedStr = new String('abc');
const boxedStrLen = (() => {
  let acc = 0;
  for (let i = 0; i < 120; i++) acc += 'xy'.length;
  return acc + boxedStr.length;
})();

// 3. Small newly-constructed TypedArray indexed by masked value (`x & 31` into len 19):
// masked_bounds must not hoist `in.bounds 31, 19` to the preheader (would deopt every call).
function countSmallMasked(codes) {
  const small = new Uint16Array(19);
  for (let i = 0; i < codes.length; i++) {
    ++small[codes[i] & 31];
  }
  let total = 0;
  for (let i = 0; i < small.length; i++) total += small[i] * (i + 1);
  return total;
}
const maskedCodes = new Uint16Array(32);
for (let i = 0; i < maskedCodes.length; i++) maskedCodes[i] = (i % 19) | ((i & 7) << 5);
let smallMaskedAcc = 0;
for (let k = 0; k < 200; k++) smallMaskedAcc += countSmallMasked(maskedCodes);

console.log(
  typedAcc,
  anyViewAcc,
  viewFallbackArr,
  viewFallbackObj,
  shadowBefore,
  shadowAfter,
  protoBefore,
  protoAfter,
  protoRestored,
  strAcc,
  strFallbackObj,
  boxedStrLen,
  smallMaskedAcc
);
