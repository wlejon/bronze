function testUshrShifts(u32) {
  let acc = 0;
  for (let i = 0; i < u32.length; i++) {
    const x = u32[i];
    const s1 = x >>> 1;
    const s2 = x >>> 2;
    const s7 = x >>> 7;
    const s25 = x >>> 25;
    const s31 = x >>> 31;
    const s0 = x >>> 0;
    const eq1 = s25 === 1 ? 1 : 0;
    const cmp1 = s7 < 0x1000000 ? 1 : 0;
    const neg = -1 >>> 1;
    const minI32 = (0x80000000 | 0) >>> 1;
    acc = (acc + s1 + s2 + s7 + s25 + s31 + eq1 + cmp1 + neg + minI32) | 0;
    if (s0 !== (x >>> 0)) return -999999;
    if (i === 0 && ((-1 >>> 0) !== 4294967295)) return -888888;
  }
  return acc;
}

function testModularRound(u32, idx) {
  const a = u32[idx & 7] | 0;
  const b = u32[(idx + 1) & 7] | 0;
  const c = u32[(idx + 2) & 7] | 0;
  const d = u32[(idx + 3) & 7];
  const e = (a >>> 7) ^ (b >>> 18) ^ (b << 14);
  const k = 0x5a827999;
  const t1 = (a + b + c + d + e + k) | 0;
  const t2 = (t1 - c + (u32[(idx + 4) & 7] | 0) - 0x7fffffff + (a >>> 25)) | 0;
  const t3 = (t1 + t2 + (d >>> 1) - (c >>> 31)) | 0;
  return (t1 ^ t2 ^ t3) | 0;
}

function testEdgeCases() {
  const halfA = 0.5;
  const halfB = 0.5;
  const fracA = 1.9;
  const fracB = 1.9;
  const n1 = (halfA + halfB) | 0;
  const n2 = (fracA + fracB) | 0;

  // Test 2^52 safety bound: (2^52 + 2^52 + 1) rounds to 2^53 (even), so low bit must match JS ToInt32.
  const big = 4503599627370496; // 2^52
  const bigSum = (big + big + 1) | 0;
  const safeNegZero = (-0.0 + 0.0) | 0;
  const bigMinus = (big - big + 7) | 0;
  return [n1, n2, bigSum, safeNegZero, bigMinus].join(",");
}

const u32 = new Uint32Array([
  0x80000000, 0xffffffff, 0x02000000, 0xdeadbeef,
  0x12345678, 0x00000001, 0x00000000, 0x7fffffff,
]);

let out = 0;
for (let r = 0; r < 500; r++) {
  out = (out ^ testUshrShifts(u32) ^ testModularRound(u32, r)) | 0;
}
console.log(out + "|" + ((-1) >>> 0) + "|" + testEdgeCases());
