'use strict';

// 1. DataView fast entries (FastReceiver::DataView) + fallback edge cases
function readU32Loop(dv, count) {
    let sum = 0;
    for (let i = 0; i < count; i++) {
        sum = (sum + dv.getUint32((i & 3) * 4, (i & 1) === 1)) | 0;
    }
    return sum >>> 0;
}

function testDataViewFast() {
    const ab = new ArrayBuffer(32);
    const dv = new DataView(ab, 8, 24);
    for (let i = 0; i < 6; i++) {
        dv.setUint32(i * 4, (0x12345678 + i * 0x01020304) >>> 0, (i & 1) === 0);
    }

    const u32be = dv.getUint32(0);
    const u32beExp = dv.getUint32(0, false);
    const u32le = dv.getUint32(4, true);
    const i32 = dv.getInt32(8, 1);
    const u16 = dv.getUint16(2, 'truthy');
    dv.setUint32(16, 0x400921fb, false);
    const f32 = Math.round(dv.getFloat32(16) * 1000);
    const f64 = dv.getFloat64(8, false);
    const objOff = dv.getUint32({ valueOf() { return 4; } }, true);
    const undefOff = dv.getUint32();
    const fracOff = dv.getUint32(4.75, true);
    const loopRes = readU32Loop(dv, 120);

    // Out-of-bounds RangeError
    let oobErr = 'none';
    try {
        dv.getUint32(22);
    } catch (e) {
        oobErr = e.name;
    }

    // Resizable / auto-length ArrayBuffer
    let resVal = -1;
    if (typeof ArrayBuffer === 'function') {
        const rab = new ArrayBuffer(16, { maxByteLength: 32 });
        const rdv = new DataView(rab, 4);
        rdv.setUint32(0, 0xdeadbeef, false);
        resVal = rdv.getUint32(0, false);
        rab.resize(2);
        try {
            rdv.getUint32(0);
        } catch (e) {
            resVal += ':' + e.name;
        }
    }

    // Subclass override must NOT take intrinsic fast path
    class SubDV extends DataView {
        getUint32(off) {
            return super.getUint32(off, true) ^ 0xff;
        }
    }
    const sub = new SubDV(ab, 8, 16);
    const subRes = sub.getUint32(0);

    // Own-property shadow changes shape -> must NOT take fast path
    const dvShadow = new DataView(ab, 8, 16);
    dvShadow.getUint32 = function () { return 424242; };
    const shadowRes = readU32Loop(dvShadow, 4);

    console.log(
        'dv:',
        u32be, u32beExp, u32le, i32, u16, f32, f64.toPrecision(6),
        objOff, undefOff, fracOff, loopRes, oobErr, resVal, subRes, shadowRes
    );
}

// 2. BigInt comparison stub (NoCollect/Pure, same-ptr, sign, length, limb 0..3)
function cmpPair(a, b) {
    let mask = 0;
    if (a < b) mask |= 1;
    if (a <= b) mask |= 2;
    if (a > b) mask |= 4;
    if (a >= b) mask |= 8;
    return mask;
}

function testBigIntCmpAndTail() {
    const base = 0x112233445566778899aabbccddeeff00112233445566778899aabbccddeeff10n;
    const cases = [
        [base, base],
        [base, base + 1n],
        [base, base - 1n],
        [base, base ^ (1n << 200n)],
        [-base, base],
        [-base, -base - 1n],
        [0n, 1n],
        [0n, -1n],
        [0n, 0n],
        [1n << 255n, (1n << 255n) - 1n],
    ];
    let out = [];
    for (const [a, b] of cases) out.push(cmpPair(a, b));

    let err = 'none';
    try {
        const x = base % 0n;
        out.push(x);
    } catch (e) {
        err = e.name;
    }

    const p = (1n << 256n) - (1n << 32n) - 977n;
    let v = base;
    for (let i = 0; i < 400; i++) {
        v = ((v * 3n + 7n) - 2n) % p;
    }
    const objAdd = { valueOf() { return 10; } } + 5;
    const strAdd = 'prefix:' + objAdd;
    console.log('cmp:', out.join(','), err, v.toString(16), strAdd);
}

testDataViewFast();
testBigIntCmpAndTail();
