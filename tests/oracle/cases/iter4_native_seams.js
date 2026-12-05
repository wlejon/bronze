// Regression tests for Iteration 4 native architectural seams:
// 1. >16-argument direct call, method call, and construct (kFixedArgOperandLimit = 64)
// 2. instanceof cell caching for exotic builtin constructors (RegExp, Map) + @@hasInstance invalidation
// 3. UTF-16 string indexing for ASCII (< 256), BMP (>= 256), and OOB + String.prototype.substr fast entry
// 4. Young-TLAB array/object literal stores under GC + lukewarm helper + multi-shape same-slot reads

function sum20(a0,a1,a2,a3,a4,a5,a6,a7,a8,a9,a10,a11,a12,a13,a14,a15,a16,a17,a18,a19) {
    return a0+a1+a2+a3+a4+a5+a6+a7+a8+a9+a10+a11+a12+a13+a14+a15+a16+a17+a18+a19;
}

class Mat4 {
    constructor(m0,m1,m2,m3,m4,m5,m6,m7,m8,m9,m10,m11,m12,m13,m14,m15,scale) {
        this.m = new Float32Array(16);
        this.setValues(m0,m1,m2,m3,m4,m5,m6,m7,m8,m9,m10,m11,m12,m13,m14,m15,scale);
    }
    setValues(m0,m1,m2,m3,m4,m5,m6,m7,m8,m9,m10,m11,m12,m13,m14,m15,scale) {
        const a = this.m;
        a[0]=m0*scale; a[1]=m1*scale; a[2]=m2*scale; a[3]=m3*scale;
        a[4]=m4*scale; a[5]=m5*scale; a[6]=m6*scale; a[7]=m7*scale;
        a[8]=m8*scale; a[9]=m9*scale; a[10]=m10*scale; a[11]=m11*scale;
        a[12]=m12*scale; a[13]=m13*scale; a[14]=m14*scale; a[15]=m15*scale;
        return this;
    }
}

let s20 = 0;
let msum = 0;
for (let i = 0; i < 200; i++) {
    s20 += sum20(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20);
    const mat = new Mat4(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,2);
    msum += mat.m[0] + mat.m[15];
}
console.log("args:", s20, msum);

// 2. instanceof RegExp / Map cell caching + custom Symbol.hasInstance invalidation
function isRe(x) { return x instanceof RegExp; }
function isMap(x) { return x instanceof Map; }
const re = /abc/;
const mp = new Map();
const plain = { a: 1 };
const arr = [1, 2];
let reHits = 0, mpHits = 0;
for (let i = 0; i < 300; i++) {
    if (isRe(" ")) reHits += 1000;
    if (isRe(plain)) reHits += 1000;
    if (isRe(arr)) reHits += 1000;
    if (isRe(re)) reHits++;
    if (isMap("x")) mpHits += 1000;
    if (isMap(plain)) mpHits += 1000;
    if (isMap(mp)) mpHits++;
}
class CustomRe extends RegExp {}
let customBefore = ("x" instanceof CustomRe);
Object.defineProperty(CustomRe, Symbol.hasInstance, { value: (v) => v === "magic", configurable: true });
let customAfterMagic = ("magic" instanceof CustomRe);
let customAfterOther = ("other" instanceof CustomRe);
// Dictionary-shaped constructor (via getter on statics) must still invalidate cell on @@hasInstance define.
function DictCtor() {}
Object.defineProperty(DictCtor, Symbol.species, { get() { return this; }, configurable: true });
function isDict(x) { return x instanceof DictCtor; }
let dictBefore = false;
for (let i = 0; i < 50; i++) dictBefore = isDict("x");
Object.defineProperty(DictCtor, Symbol.hasInstance, { value: (v) => v === "x", configurable: true });
let dictAfter = isDict("x");
console.log("instanceof:", reHits, mpHits, customBefore, customAfterMagic, customAfterOther, dictBefore, dictAfter);

// 3. UTF-16 string indexing (ASCII < 256, BMP >= 256, OOB) + substr fast entry
const u16 = "ab\u03A9cd\u4E2Def";
let outChars = "";
for (let i = 0; i <= u16.length; i++) {
    const ch = u16[i];
    outChars += ch === undefined ? "<EOF>" : ch;
}
console.log("utf16:", outChars, u16.substr(1, 3), u16.substr(-3, 2), u16.substr(2));

// 4. Lukewarm helper + multi-shape same-slot reads + young array/object literals
function readType(n) { return n.type + ":" + n.pos; }
const nodes = [
    { type: "A", pos: 1, a: 10 },
    { type: "B", pos: 2, b: 20 },
    { type: "C", pos: 3, c: 30 },
    { type: "D", pos: 4, d: 40 },
    { type: "E", pos: 5, e: 50 },
];
let acc = [];
for (let i = 0; i < 500; i++) {
    const n = nodes[i % nodes.length];
    acc = [readType(n), { x: i * 1.5, y: i * 2.5 }];
}
console.log("misc:", acc[0], acc[1].x, acc[1].y);
