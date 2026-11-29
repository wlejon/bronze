// 1. Unified Object.create(Ctor.prototype) and new Ctor() shapes
function Pt(x, y) {
    this.x = x;
    this.y = y;
}
Pt.zero = function () {
    const o = Object.create(Pt.prototype);
    o.x = 0;
    o.y = 0;
    return o;
};
Pt.prototype.sum = function () {
    return this.x + this.y;
};
let ptSum = 0;
for (let i = 0; i < 200; i++) {
    const p = (i & 1) === 0 ? new Pt(i, i + 1) : Pt.zero();
    if ((i & 1) === 1) {
        p.x = i;
        p.y = i + 2;
    }
    ptSum += p.sum();
}
console.log("pt:", ptSum);

class Base {
    constructor(a) { this.a = a; }
}
class Sub extends Base {
    constructor(a, b) { super(a); this.b = b; }
}
const s1 = new Sub(10, 20);
const s2 = Object.create(Sub.prototype);
s2.a = 30;
s2.b = 40;
console.log("sub:", s1.a + s1.b + s2.a + s2.b);

// 2. BigInt comparisons, div/mod (shift==0, shift!=0, negative, >576-bit)
const P = (1n << 256n) - (1n << 32n) - 977n;
const A = ((1n << 512n) - 12345678901234567890123456789n);
const B = (1n << 255n) + 987654321n;
console.log("bigcmp:", P < A, P <= P, A > P, B >= P, P === P, -P < P, (-1n) == -1n, 0n === -0n);
console.log("bigmod0:", (A % P).toString(16), (A / P).toString(16));
console.log("bigmodneg:", ((-A) % P).toString(16), ((-A) / B).toString(16));
const H1 = (1n << 700n) - 777n;
const H2 = (1n << 300n) + 12345n;
console.log("bigheap:", (H1 / H2).toString(16), (H1 % H2).toString(16));

// 3. Number.isFinite / Number.isNaN / isFinite / isNaN
const vals = [42, 0, -0, NaN, Infinity, -Infinity, "42", "NaN", null, undefined, { valueOf: () => 5 }];
let fMask = "";
for (let i = 0; i < vals.length; i++) {
    const v = vals[i];
    fMask += (Number.isFinite(v) ? "1" : "0") + (Number.isNaN(v) ? "1" : "0") +
             (isFinite(v) ? "1" : "0") + (isNaN(v) ? "1" : "0") + "|";
}
console.log("finite:", fMask);

// 4. DataView fast paths (BE/LE, default offset, bounds)
const dv = new DataView(new ArrayBuffer(16));
dv.setUint32(0, 0x12345678);
dv.setUint32(4, 0x9abcdef0, true);
dv.setFloat64(8, -123.625, false);
console.log("dv:", dv.getUint32(), dv.getUint32(0, true), dv.getUint32(4, true), dv.getFloat64(8));
let dvErr = false;
try {
    dv.getUint32(14);
} catch (e) {
    dvErr = e instanceof RangeError;
}
console.log("dvErr:", dvErr);

// 5. Uint32Array bitwise round-trip elimination
const u32 = new Uint32Array([0, 0x7fffffff, 0x80000000, 0xffffffff, 0x12345678]);
let uAcc = 0;
for (let i = 0; i < 52; i++) {
    const ins = u32[i % 5];
    uAcc = (uAcc ^ ((ins & 0x7f) | ((ins >>> 7) & 0x1f) | ((ins >> 3) << 1))) | 0;
}
console.log("u32:", uAcc >>> 0);
