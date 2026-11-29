// 64-bit limb BigInt arithmetic, Knuth Algorithm D edge cases, conversions, and views.
const P = 0x7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffedn; // 2^255 - 19
const Q = 0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffn; // 2^256 - 1
const R = 0x10000000000000000n; // 2^64
const S = (1n << 512n) + (1n << 384n) + 0x123456789abcdef0fedcba9876543210n;
const BIG = (1n << 1024n) - 12345678901234567890123456789n;

console.log((Q + 1n).toString(16));
console.log((Q - 1n).toString(16));
console.log((P * P % R).toString(16));
console.log((S / P).toString(16), (S % P).toString(16));
console.log((BIG / S).toString(10), (BIG % S).toString(10));
console.log(((-S) / P).toString(16), ((-S) % P).toString(16));

// Knuth D add-back / high-qhat cases (divisor top limb >= 2^63, qhat = 2^64-1 or add-back triggered).
const D1 = (0x8000000000000000n << 64n) | 0xffffffffffffffffn;
const N1 = (D1 << 64n) - 1n;
console.log((N1 / D1).toString(16), (N1 % D1).toString(16));
const D2 = (0xffffffffffffffffn << 128n) | 0x0000000000000001n;
const N2 = (0xffffffffffffffffn << 256n) | (0xfffffffffffffffen << 128n) | 0x123456789abcdef0n;
console.log((N2 / D2).toString(16), (N2 % D2).toString(16));

// Shifts, bitwise, asIntN, asUintN, decimal & radix 36.
console.log(((1n << 64n) >> 1n).toString(16));
console.log((-(1n << 64n) - 1n >> 64n).toString(10));
console.log((-1n & Q).toString(16), (-2n | 1n).toString(10), (Q ^ -1n).toString(10));
console.log(BigInt.asIntN(64, -1n), BigInt.asUintN(64, -1n), BigInt.asIntN(128, (1n << 127n) - 1n));
console.log(BigInt.asIntN(128, 1n << 127n), BigInt.asUintN(65, -3n));
console.log(BIG.toString(36), BIG.toString(2).length);
console.log(Number(Q), Number(-P), Number(1n << 53n), Number((1n << 53n) + 1n), Number((1n << 53n) + 3n));
console.log(9007199254740993n > 9007199254740992, 9007199254740993n == 9007199254740993n, (-0n) === 0n);

// BigInt64Array / BigUint64Array interop
const i64a = new BigInt64Array(2);
const u64a = new BigUint64Array(i64a.buffer);
i64a[0] = -1n;
i64a[1] = -(1n << 63n);
console.log(i64a[0], u64a[0], i64a[1], u64a[1]);
