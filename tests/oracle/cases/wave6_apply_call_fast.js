class Ctor {
    constructor(x) { this.x = x; }
}

function add3(a, b, c) {
    const extra = new.target === undefined ? 0 : 1000;
    return (this ? this.base : 0) + (a ?? 0) + (b ?? 0) + (c ?? 0) + extra;
}

function sumVar(...xs) {
    let s = 0;
    for (let i = 0; i < xs.length; ++i) s += xs[i] ?? 0;
    return s + (this ? this.base : 0);
}

const ctx = { base: 10 };
const numArr = [1, 2, 3];
const emptyArr = [];
const holeyArr = [4, , 6];
const bigArr = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10];
const objArr = [{ k: 1 }, { k: 2 }, { k: 3 }];

let acc = 0;
for (let i = 0; i < 500; ++i) {
    acc += add3.call(ctx, 1, 2, 3);
    acc += add3.call(ctx, 1);
    acc += add3.apply(ctx, numArr);
    acc += add3.apply(ctx, emptyArr);
    acc += add3.apply(ctx, holeyArr);
    acc += sumVar.apply(ctx, bigArr);
    acc += sumVar.call(ctx, 7, 8);
    acc += Math.max.call(null, 5, 9, 2);
}

const arrRes = objArr.map(function (o) { return o.k; });
function pickK(a, b, c) {
    // Force minor GC work while forwarding object array elements.
    const tmp = [];
    for (let i = 0; i < 64; ++i) tmp.push({ v: i });
    return a.k + b.k + c.k + tmp.length;
}
let gcAcc = 0;
for (let i = 0; i < 200; ++i) gcAcc += pickK.apply(null, objArr);

let ctorThrewCall = false;
try { Ctor.call({}, 1); } catch (e) { ctorThrewCall = e instanceof TypeError; }
let ctorThrewApply = false;
try { Ctor.apply({}, [1]); } catch (e) { ctorThrewApply = e instanceof TypeError; }

console.log("acc", acc, "arrRes", arrRes.join(","), "gcAcc", gcAcc, "ctor", ctorThrewCall, ctorThrewApply);
