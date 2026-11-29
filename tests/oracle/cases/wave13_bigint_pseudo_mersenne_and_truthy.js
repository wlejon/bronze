"use strict";

// Exhaustively tests 4-limb pseudo-Mersenne BigInt modular reduction (2^256 - c and 2^255 - c)
// across an=4..8, carries, b-1/b/b+1 boundaries, negative dividends, and Int32 NumTruthy.

const SECP256K1_P = (1n << 256n) - 0x1000003d1n;
const P256_M1 = (1n << 256n) - 1n;
const P256_MAXC = (1n << 256n) - ((1n << 64n) - 1n);
const ED25519_P = (1n << 255n) - 19n;
const P255_MAXC = (1n << 255n) - ((1n << 62n) - 1n);

// Non-pseudo-Mersenne prime (secp256k1 order n) to exercise Barrett fallback alongside pseudo-Mersenne.
const SECP256K1_N = 0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141n;

const MODS = [SECP256K1_P, P256_M1, P256_MAXC, ED25519_P, P255_MAXC, SECP256K1_N];

function checkMod(a, m) {
  const r = a % m;
  // Cross-check r = a - q*m by recomposing from native division & multiplication bounds:
  const q = a / m;
  const recomposed = q * m + r;
  if (recomposed !== a) throw new Error("recompose mismatch for " + m);
  if (a >= 0n && (r < 0n || r >= m)) throw new Error("range(+) mismatch");
  if (a < 0n && (r > 0n || r <= -m)) throw new Error("range(-) mismatch");
  return r;
}

let digest = 0n;
const two512 = 1n << 512n;
for (let mi = 0; mi < MODS.length; mi++) {
  const m = MODS[mi];
  const samples = [
    m - 1n,
    m,
    m + 1n,
    2n * m - 1n,
    2n * m,
    2n * m + 1n,
    (1n << 255n) - 1n,
    1n << 255n,
    (1n << 256n) - 1n,
    1n << 256n,
    (1n << 320n) + 0x123456789abcdef0123456789abcdef0n,
    (1n << 384n) - 7n,
    (1n << 448n) - 0xdeadbeefcafebaben,
    two512 - 1n,
    ((1n << 256n) - 1n) * ((1n << 256n) - 1n),
    m * m - 1n,
    m * m + 1n,
  ];
  // Also run simulated elliptic-curve chained mul-mod loop.
  let x = (0x79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798n % m) + 3n;
  for (let i = 0; i < 80; i++) {
    x = checkMod(x * x + BigInt(i) * (1n << 192n) + 7n, m);
    samples.push(x);
  }
  for (let si = 0; si < samples.length; si++) {
    const a = samples[si];
    const rPos = checkMod(a, m);
    const rNeg = checkMod(-a, m);
    digest = (digest * 1315423911n + rPos + (rNeg < 0n ? -rNeg * 3n : 0n) + 1n) & ((1n << 128n) - 1n);
  }
}

// NumTruthy on ((x >>> 25) & 32) / exact Int32 values (matching RV32 decoder pattern).
function evalTruths(arr) {
  let acc = 0;
  for (let r = 0; r < 200; r++) {
    for (let i = 0; i < arr.length; i++) {
      const insn = arr[i];
      const f7 = insn >>> 25;
      const cond = f7 & 32;
      const a = insn | 0;
      const picked = cond ? a >> (insn & 31) : a >>> (insn & 31);
      if ((picked & 1) ? true : false) acc = (acc + picked) | 0;
      if (f7 & 32 ? 1 : 0) acc = (acc + 7) | 0;
    }
  }
  return acc;
}

const insns = [0, 1, -1, 0x40000033 | 0, 0x3fffffff, 0x80000000 | 0, 0x40000013 | 0, 0x01234567];
console.log(digest.toString(16) + "|" + evalTruths(insns));
