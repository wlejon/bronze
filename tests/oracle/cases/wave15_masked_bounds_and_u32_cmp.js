"use strict";

// Tests masked TypedArray bounds-check hoisting (& mask, >>> shift),
// safe deopt on undersized arrays, unsigned 32-bit comparisons (a >>> 0 < b >>> 0),
// narrow i8/i16 load zero-extension coalescing, and !(cmp) boolean folding.

function stepMasked(regs, u8, u16, i8, n, seed) {
  let acc = 0;
  for (let i = 0; i < n; i++) {
    const insn = (seed + Math.imul(i, 0x9e3779b1)) | 0;
    const rs1 = (insn >>> 15) & 31;
    const rs2 = (insn >>> 20) & 31;
    const rd = (insn >>> 7) & 31;
    const f7 = insn >>> 25; // 0..127

    const a = regs[rs1];
    const b = regs[rs2];
    const eq = a === b;
    const notEq = !eq;
    const ne = a !== b;
    const notNe = !ne;

    const lt = (a >>> 0) < (b >>> 0);
    const le = (a >>> 0) <= (b >>> 0);
    const gt = (a >>> 0) > (b >>> 0);
    const ge = (a >>> 0) >= (b >>> 0);
    const ltc = (a >>> 0) < 0x80000000;
    const gtc = (a >>> 0) >= 0xffffffff;

    const byteVal = u8[insn & 255];
    const u16Val = u16[f7 & 127];
    const i8Val = i8[rs1];
    regs[rd] = (a + b + (notEq ? 1 : 0) + (notNe ? 2 : 0) +
                (lt ? 3 : 0) + (le ? 5 : 0) + (gt ? 7 : 0) + (ge ? 11 : 0) +
                (ltc ? 13 : 0) + (gtc ? 17 : 0) + byteVal + u16Val + i8Val) | 0;
    acc = (acc ^ regs[rd]) | 0;
  }
  return acc;
}

const regs = new Int32Array(32);
for (let i = 0; i < 32; i++) regs[i] = (i * 0x11111111) | 0;
regs[5] = -1 | 0;
regs[6] = 0x7fffffff | 0;
regs[7] = 0x80000000 | 0;
regs[8] = 0;

const u8 = new Uint8Array(256);
const u16 = new Uint16Array(128);
const i8 = new Int8Array(32);
for (let i = 0; i < 256; i++) u8[i] = (i * 13 + 7) & 255;
for (let i = 0; i < 128; i++) u16[i] = (i * 513 + 9) & 65535;
for (let i = 0; i < 32; i++) i8[i] = i - 16;

const warm1 = stepMasked(regs, u8, u16, i8, 200, 0x12345678);
const warm2 = stepMasked(regs, u8, u16, i8, 500, 0x87654321);

// Undersized array with >= 16 reads must fall back cleanly to generic undefined.
const small = new Uint8Array(16);
for (let i = 0; i < 16; i++) small[i] = i + 1;
let smallSum = 0;
for (let i = 0; i < 64; i++) {
  const v = small[i & 31];
  smallSum += v === undefined ? 100 : v;
}

console.log([warm1, warm2, regs[10] >>> 0, smallSum].join("|"));
