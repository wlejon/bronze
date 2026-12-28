// A dividend of 1024 bits that is moved up a limb to be divided, windows wider
// than any BigInt is, and the bits of negative numbers at the ends of a limb.
const B = 1n << 64n;
let wrong = 0;
for (let n = 9n; n < 16n; n++) {
  for (const low of [1n, 5n, B - 1n]) {
    const divisor = B ** n / 3n + low, dividend = (1n << 1024n) - low;
    const q = dividend / divisor, r = dividend % divisor;
    if (q * divisor + r !== dividend || r < 0n || r >= divisor) wrong++;
  }
}
console.log("wide division, wrong:", wrong);

for (const bits of [2 ** 24 + 1, 2 ** 31, 2 ** 32 + 1, 2 ** 53 - 1]) {
  console.log(bits, BigInt.asIntN(bits, 5n), BigInt.asIntN(bits, -5n), BigInt.asUintN(bits, 5n), BigInt.asUintN(bits, 1n << 64n));
}
try { BigInt.asUintN(2 ** 53 - 1, -1n); } catch (e) { console.log(e.name); }

const edges = [-(B ** 2n), -B - 1n, -B, 1n - B, -(1n << 63n), -1n, 1n, (1n << 63n) - 1n, B - 1n, B, B ** 2n - 1n];
for (const a of edges) {
  console.log(~a, a >> 1n, a >> 63n, a >> 64n, a >> 65n, a >> 200n, a << 1n, a << 64n);
  console.log(edges.map((b) => [a & b, a | b, a ^ b, a + b, a - b].join()).join(" "));
}
