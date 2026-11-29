const p256 = (1n << 256n) - (1n << 32n) - 977n;
const p255 = (1n << 255n) - 19n;
const w4 = 1n << 192n; // 4-limb power of word (1 << (3 * 64))
const mods = [p256, p255, w4, (1n << 256n) - 1n];

let acc = 0n;
const mask = (1n << 256n) - 1n;
for (let iter = 0; iter < 50; iter++) {
  for (let m of mods) {
    const x4 = (1n << 200n) + BigInt(iter * 131 + 7);
    const x5 = (1n << 290n) + BigInt(iter * 997 + 19);
    const x8 = ((m - 3n) * (m - 5n));
    for (let a of [0n, x4, x5, x8, m * 7n, -x4, -x8, -(m * 3n)]) {
      const r = a % m;
      const q = a / m;
      if (q * m + r !== a) throw new Error("mod identity failed");
      acc = (acc + r) & mask;
    }
    const sum = (x4 + (m - 1n));
    const diff = (x5 - x4);
    const prod = ((mask - BigInt(iter)) * (mask - BigInt(iter * 3)));
    acc = (acc ^ (sum % m) ^ (diff % m) ^ (prod % m)) & mask;
  }
}
console.log(acc.toString(16));

// Number(big) and mixed BigInt vs Number comparisons across boundaries
const vals = [
  0n, 1n, -1n, 5n, -5n,
  (1n << 53n) - 1n, 1n << 53n, (1n << 53n) + 1n, -(1n << 53n) - 1n,
  (1n << 64n) - 1n, 1n << 64n, (1n << 64n) + 1n, -(1n << 64n),
  (1n << 128n) + 7n, -(1n << 128n) - 7n,
];
console.log(vals.map((v) => String(Number(v))).join(","));

const nums = [0, -0, 1, -1, 4.5, 5.5, -4.5, -5.5, 2 ** 53 - 1, 2 ** 53, 2 ** 53 + 2, 2 ** 64, -(2 ** 64), Infinity, -Infinity, NaN];
let cmpMask = "";
for (let b of vals) {
  for (let n of nums) {
    cmpMask += (b < n ? "1" : "0") + (b <= n ? "1" : "0") + (b > n ? "1" : "0") + (b >= n ? "1" : "0");
  }
}
console.log(cmpMask);
