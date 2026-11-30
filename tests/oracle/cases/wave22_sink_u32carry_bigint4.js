'use strict';

// 1. Cold-only multi-input code sinking: hot loop computes integer path while
// cold deopt / OOB / exception exit still sees the exact multi-input float sum.
function sinkColdFloatChain(arr, iters, forceOobAt) {
    let a = 0x12345678 | 0;
    let b = 0x9abcdef0 | 0;
    let c = 0x0fedcba9 | 0;
    let caught = 0;
    for (let i = 0; i < iters; i++) {
        const idx = (i === forceOobAt) ? 9999 : (i & 7);
        const s = (a >>> 0) + (b >>> 0) + (c >>> 0);
        try {
            const w = arr[idx];
            if (w === undefined) throw new RangeError('oob:' + s);
            a = (a + b + w) | 0;
            b = (b ^ c ^ a) | 0;
            c = (c + 0x5a827999) | 0;
        } catch (e) {
            caught += Number(e.message.slice(4)) | 0;
        }
    }
    return (a >>> 0) + (b >>> 0) + (c >>> 0) + (caught >>> 0);
}

function testColdSinking() {
    const arr = new Uint32Array([1, 2, 3, 4, 5, 6, 7, 8]);
    const normal = sinkColdFloatChain(arr, 100, -1);
    const hitCold = sinkColdFloatChain(arr, 100, 77);
    console.log('sink:', normal, hitCold);
}

// 2. Exact u32-sum / 2^k | 0 integer lowering + negative/sub guards
function testU32CarryLower() {
    const u = [0, 1, 0x7fffffff, 0x80000000, 0xffffffff, 0x12345678, 0xfedcba98];
    let acc = 0;
    for (let i = 0; i < u.length; i++) {
        const a = u[i], b = u[(i + 1) % u.length], c = u[(i + 2) % u.length];
        const d = u[(i + 3) % u.length], e = u[(i + 4) % u.length];
        const s2 = (a >>> 0) + (b >>> 0);
        const s5 = (a >>> 0) + (b >>> 0) + (c >>> 0) + (d >>> 0) + (e >>> 0);
        const c32 = (s5 / 2 ** 32) | 0;
        const c32m = (s5 * 2 ** -32) | 0;
        const c1 = (s2 / 2) | 0;      // can saturate >= 2^31 when s2 >= 2^32 - 2
        const c16 = (s5 / 65536) | 0;
        const c31 = ((s2 + 0xffffffff) / 2147483648) | 0;
        // Must NOT trigger u32-sum fast path (contains subtraction / signed int)
        const subCase = (((a >>> 0) - (b >>> 0)) / 2 ** 32) | 0;
        const negCase = ((((a | 0) + (b >>> 0)) / 2 ** 32)) | 0;
        acc = (acc + c32 + c32m + c1 + c16 + c31 + subCase + negCase) | 0;
    }
    // 16 terms of 0xffffffff: 16 * (2^32 - 1) = 15*2^32 + (2^32 - 16) -> >>32 is 15
    const x = 0xffffffff | 0;
    const s16 = (x >>> 0) + (x >>> 0) + (x >>> 0) + (x >>> 0) +
                (x >>> 0) + (x >>> 0) + (x >>> 0) + (x >>> 0) +
                (x >>> 0) + (x >>> 0) + (x >>> 0) + (x >>> 0) +
                (x >>> 0) + (x >>> 0) + (x >>> 0) + (x >>> 0);
    const max16 = (s16 / 2 ** 32) | 0;
    console.log('u32carry:', acc, max16);
}

// 3. Zero-canary <= 4 limb BigInt Add/Sub/Mul/Mod + GC stress
function testBigIntSmall4() {
    const p = (1n << 256n) - (1n << 32n) - 977n;
    const limbs = [
        0n,
        1n,
        -1n,
        2n,
        -3n,
        (1n << 64n) + 7n,
        (1n << 128n) - 5n,
        (1n << 192n) + (1n << 65n) - 11n,
        (1n << 255n) - 19n,
        p - 1n,
    ];
    let acc = 0n;
    for (let r = 0; r < 25; r++) {
        for (let i = 0; i < limbs.length; i++) {
            const x = limbs[i];
            const y = limbs[(i * 3 + r) % limbs.length];
            const s = (x + y) % p;
            const d1 = (0n - x) + (x - y) - (y - x);
            const m1 = (x * 2n) + (3n * y) + (x * y);
            acc = (acc + s + d1 + m1) % p;
        }
    }
    console.log('bi4:', acc.toString(16));
}

testColdSinking();
testU32CarryLower();
testBigIntSmall4();
