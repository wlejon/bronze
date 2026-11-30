'use strict';

// 1. 32-bit rotates (Ror32 fusion) and multi-use shift non-skip checks
function testRotates() {
    const rotr = (w, s) => (w >>> s) | (w << (32 - s));
    const rotlOrd = (w, s) => (w << (32 - s)) | (w >>> s);
    let x = 0x9E3779B9 | 0;
    let y = -0x12345678 | 0;
    let multiSum = 0;

    // Constant shifts 1..31 via helper calls / unrolled cases
    const ks = [1, 2, 3, 6, 7, 11, 13, 17, 18, 19, 22, 25, 30, 31];
    x = rotr(x, 1) ^ rotlOrd(y, 1);
    x = (x + rotr(y, 7)) | 0;
    y = rotlOrd(x, 11) ^ rotr(x, 18);
    x = rotr(x, 19) ^ rotlOrd(y, 25);
    y = rotr(y, 31) ^ rotlOrd(x, 31);

    // Multi-use shift: sh and shr have >1 user, must NOT be skipped
    const a = (x >>> 13);
    const b = (x << 19);
    multiSum = (a | b) ^ a ^ b;

    // Negative high-bit input in loop
    for (let i = 0; i < 64; i++) {
        x = (rotr(x, 7) ^ rotlOrd(y, 17) ^ (y >>> 3)) | 0;
        y = (rotr(y, 13) + (x << 22 | x >>> 10)) | 0;
    }
    console.log('rot:', x >>> 0, y >>> 0, multiSum >>> 0, ks.length);
}

// 2. 32-bit funnel shifts (Shrd32 fusion) + register pressure (spilled shrd)
function testFunnelShift() {
    const shrSH = (h, s) => h >>> s;
    const shrSL = (h, l, s) => (h << (32 - s)) | (l >>> s);
    const rotrSH = (h, l, s) => (h >>> s) | (l << (32 - s));
    const rotrSL = (h, l, s) => (h << (32 - s)) | (l >>> s);

    let ah = 0x6A09E667 | 0, al = 0xF3BCC908 | 0;
    let bh = 0xBB67AE85 | 0, bl = 0x84CAA73B | 0;
    let ch = 0x3C6EF372 | 0, cl = 0xFE94F82B | 0;
    let dh = 0xA54FF53A | 0, dl = 0x5F1D36F1 | 0;
    let eh = 0x510E527F | 0, el = 0xADE682D1 | 0;
    let fh = 0x9B05688C | 0, fl = 0x2B3E6C1F | 0;
    let gh = 0x1F83D9AB | 0, gl = 0xFB41BD6B | 0;
    let hh = 0x5BE0CD19 | 0, hl = 0x137E2179 | 0;

    for (let i = 0; i < 40; i++) {
        const s1h = rotrSH(eh, el, 14) ^ rotrSH(eh, el, 18) ^ shrSH(eh, 1);
        const s1l = rotrSL(eh, el, 14) ^ rotrSL(eh, el, 18) ^ shrSL(eh, el, 7);
        const s0h = rotrSH(ah, al, 28) ^ ((al >>> 2) | (ah << 30)) ^ ((ah << 25) | (al >>> 7));
        const s0l = rotrSL(ah, al, 28) ^ ((ah >>> 2) | (al << 30)) ^ ((al << 25) | (ah >>> 7));
        const t1l = (hl >>> 0) + (s1l >>> 0) + (ch ^ fh);
        const t1h = (hh + s1h + (bh ^ gh) + ((t1l / 2 ** 32) | 0)) | 0;
        const nAl = (t1l + (s0l >>> 0)) | 0;
        const nAh = (t1h + s0h + (((((t1l >>> 0) + (s0l >>> 0)) / 2 ** 32) | 0))) | 0;
        hh = gh; hl = gl; gh = fh; gl = fl; fh = eh; fl = el;
        eh = (dh + t1h) | 0; el = (dl + t1l) | 0;
        dh = ch; dl = cl; ch = bh; cl = bl; bh = ah; bl = al;
        ah = nAh; al = nAl;
    }
    console.log('shrd:', ah >>> 0, al >>> 0, eh >>> 0, el >>> 0, hh >>> 0, hl >>> 0);
}

// 3. Op::Pow constant folding + fdiv_pow2 edges
function testPowFold() {
    let x = 3.5;
    let negZero = -0.0;
    let vals = [0, 0xFFFFFFFF, 0x7FFFFFFF, 0x80000000, 1];
    let hiSum = 0;
    for (let i = 0; i < vals.length; i++) {
        for (let j = 0; j < vals.length; j++) {
            const sum = (vals[i] >>> 0) + (vals[j] >>> 0);
            hiSum = (hiSum + ((sum / 2 ** 32) | 0)) | 0;
        }
    }
    const edgePow = [
        2 ** 32,
        2 ** 0,
        2 ** -10,
        (-2) ** 3,
        (-2) ** 4,
        (-1) ** Infinity,
        1 ** Infinity,
        NaN ** 0,
        negZero ** 0,
        Object.is(negZero ** 1, -0.0),
        Object.is(x ** 1, 3.5),
        (x + 1.25) ** 0,
        (-5.5) ** 2,
        4 ** -1,
    ];
    console.log('pow:', hiSum, edgePow.map(String).join(','));
}

// 4. 256-bit BigInt Add/Sub/Mul/Mod + GC stress
function testBigInt256() {
    const secpP = (1n << 256n) - (1n << 32n) - 977n;
    const edP = (1n << 255n) - 19n;
    const p256 = (1n << 256n) - (1n << 224n) + (1n << 192n) + (1n << 96n) - 1n;

    let a = 0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798n;
    let b = 0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8n;
    let acc = 0n;

    for (let i = 0; i < 600; i++) {
        const s = (a + b) % secpP;
        const d = (a - b) % secpP;
        const m = (a * b) % secpP;
        const e = ((a * a) + (b * b) - 19n) % edP;
        const n = ((-m) % p256);
        const z = (a - a) + (b - b);
        const borrowCollapse = (secpP + 5n) - secpP; // collapses 4 limbs -> 1 limb (5n)
        const carry5 = (secpP + secpP) % secpP;
        const negAdd = (-a) + b;
        acc = (acc + s + d + m + e + n + z + borrowCollapse + carry5 + (negAdd < 0n ? -negAdd : negAdd)) % secpP;
        a = (s ^ 0x123456789abcdef0n) % secpP;
        b = (m + 7n) % secpP;
    }

    // Exact boundary cases around secpP and edP
    const exactSecpMod = secpP % secpP;
    const plusOneSecpMod = (secpP + 1n) % secpP;
    const exactEdMod = edP % edP;
    const negEdMod = (-edP - 3n) % edP;
    const zeroMul = 0n * secpP + secpP * 0n;

    console.log(
        'bi:',
        acc.toString(16),
        exactSecpMod.toString(),
        plusOneSecpMod.toString(),
        exactEdMod.toString(),
        negEdMod.toString(),
        zeroMul.toString()
    );
}

testRotates();
testFunnelShift();
testPowFold();
testBigInt256();
