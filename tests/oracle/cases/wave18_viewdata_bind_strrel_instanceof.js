'use strict';

function assert(cond, msg) {
    if (!cond) throw new Error('ASSERT FAILED: ' + msg);
}

// 1. TypedArray LICM: conditional null window + loop-invariant view_data
function inflateLike(s, n, useWin) {
    let acc = 0;
    for (let i = 0; i < n; i++) {
        if (useWin) {
            acc += s.window[i & 3];
        }
        acc += (s.out[i] ^ 3);
    }
    return acc;
}

function testTypedArrayLicm() {
    const outSmall = new Uint8Array([10, 20, 30, 40, 50, 60, 70, 80]);
    const bigBacking = new ArrayBuffer(4096);
    const viewFull = new Int32Array(bigBacking, 16, 64);
    for (let i = 0; i < viewFull.length; i++) viewFull[i] = i * 7 - 5;

    // Must not dereference s.window when useWin === false
    const sNull = { window: null, out: outSmall };
    assert(inflateLike(sNull, 8, false) === 368, 'null window skipped');

    // Run both branches and subarray with non-zero byteOffset + external large buffer
    const sub = viewFull.subarray(5, 37);
    let sum = 0;
    for (let rep = 0; rep < 200; rep++) {
        for (let i = 0; i < sub.length; i++) {
            if ((i & 1) === 0) sum += sub[i];
            else sum -= sub[i];
        }
    }
    console.log('ta_licm:', inflateLike({ window: new Uint8Array([1, 2, 3, 4]), out: outSmall }, 8, true), sum);
}

// 2. Function.prototype.bind with inline EnvHeader slots
function sumBind(a, b, c, d, e, f, g, h, i, j) {
    const tmp = { v: (this && this.base) || 0 };
    return tmp.v + (a || 0) + (b || 0) * 2 + (c || 0) * 3 + (d || 0) * 4 +
           (e || 0) * 5 + (f || 0) * 6 + (g || 0) * 7 + (h || 0) * 8 +
           (i || 0) * 9 + (j || 0) * 10;
}

function testBind() {
    const ctx = { base: 100 };
    const f0 = sumBind.bind(ctx);
    const f2 = sumBind.bind(ctx, 1, 2);
    const f5 = sumBind.bind(ctx, 1, 2, 3, 4, 5);
    const f8 = sumBind.bind(ctx, 1, 2, 3, 4, 5, 6, 7);
    const f9 = sumBind.bind(ctx, 1, 2, 3, 4, 5, 6, 7, 8, 9);
    const chained = f2.bind({ base: 999 }, 3, 4);

    // Fewer args than target arity, exact <= 8 fast path, > 8 slow path
    const r0 = f0(1, 2);
    const r2 = f2(3, 4, 5, 6);
    const r5 = f5(6, 7, 8);
    const r8 = f8(8);
    const r9 = f9(10);
    const rc = chained(5);

    // Bound constructor + superConstruct + GC stress
    class Base {
        constructor(x, y, z) {
            this.val = x * 100 + y * 10 + z;
        }
    }
    const BoundBase = Base.bind({ ignored: 1 }, 4, 5);
    class Sub extends Base {
        constructor(k) {
            super(k);
            this.tag = 1;
        }
    }
    Object.setPrototypeOf(Sub, BoundBase);
    let acc = 0;
    for (let k = 0; k < 200; k++) {
        const b = new BoundBase(k & 7);
        const s = new Sub(k & 3);
        acc += b.val + s.val + (b instanceof BoundBase ? 1 : 0) + (s instanceof Sub ? 1 : 0);
    }
    console.log('bind:', r0, r2, r5, r8, r9, rc, BoundBase.name, BoundBase.length, acc);
}

// 3. Inline Latin-1 string relational comparisons + edge cases
function cmpAll(a, b) {
    return (a < b ? 1 : 0) | ((a <= b ? 1 : 0) << 1) | ((a > b ? 1 : 0) << 2) | ((a >= b ? 1 : 0) << 3);
}

function testStringRel() {
    const cases = [
        ['0', '0'], ['0', '9'], ['9', '0'], ['a', 'z'], ['Z', 'a'],
        ['a', 'ab'], ['ab', 'a'], ['ab', 'ac'], ['abc', 'abc'],
        ['', ''], ['', 'a'], ['a', ''],
        ['\u0080', '\u00ff'], ['\u00ff', '\u0080'], ['\u00ff', '\u0100'],
        ['\u2603', '\u2604'], ['\u2603', '\u2603'],
        ['prefix_alpha_beta_gamma'.slice(7), 'alpha_beta_gamma'],
        ['prefix_alpha_beta_gamma'.slice(7), 'alpha_beta_gamn'],
        ['xxxxxxxxxx' + 'yyyyyyyyyy' + 'a', 'xxxxxxxxxx' + 'yyyyyyyyyy' + 'b'],
        ['10', 2], [2, '10'], ['a', 1], [1, 'a'],
        [10n, '9'], [{ valueOf: () => 5 }, '6']
    ];
    const out = [];
    for (let i = 0; i < cases.length; i++) {
        out.push(cmpAll(cases[i][0], cases[i][1]));
    }
    // Hot char classifier loop
    const sample = 'var foo_123 = bar9 + Z0;';
    let digits = 0, lowers = 0, uppers = 0;
    for (let rep = 0; rep < 100; rep++) {
        for (let i = 0; i < sample.length; i++) {
            const ch = sample[i];
            if (ch >= '0' && ch <= '9') digits++;
            else if (ch >= 'a' && ch <= 'z') lowers++;
            else if (ch >= 'A' && ch <= 'Z') uppers++;
        }
    }
    console.log('strrel:', out.join(','), digits, lowers, uppers);
}

// 4. instanceof across Plain, TypedArray, Array, Function, Proxy, primitive & mega shapes
class RootA {}
class MidB extends RootA {}
class LeafC extends MidB {}
class OtherX {}
const PolyCtors = Array.from({ length: 14 }, (_, i) => {
    return class C { constructor() { this.id = i; } };
});

function testInstanceof() {
    const a = new RootA();
    const b = new MidB();
    const c = new LeafC();
    const x = new OtherX();
    const ta = new Float32Array(4);
    const bareArr = [1, 2, 3];
    const propArr = [1, 2, 3];
    propArr.extra = 42;
    const fn = function() {};
    const px = new Proxy({}, {});

    const objs = [a, b, c, x, ta, bareArr, propArr, fn, px, null, undefined, 42, 'hi', true, Symbol('s')];
    for (let k = 0; k < PolyCtors.length; k++) objs.push(new PolyCtors[k]());

    let mask = 0;
    for (let rep = 0; rep < 30; rep++) {
        for (let i = 0; i < objs.length; i++) {
            const o = objs[i];
            if (o instanceof RootA) mask += 1;
            if (o instanceof Array) mask += 2;
            if (o instanceof Float32Array) mask += 4;
            if (o instanceof OtherX) mask += 8;
        }
    }
    console.log('instanceof:', mask);
}

testTypedArrayLicm();
testBind();
testStringRel();
testInstanceof();
