// Split __bronze_elem_get_stub fast paths (inline, dict, absent, number, fallback)
// and guard-exit SlotStore sinking across Planck-style scratch Vec2 chains with
// mid-chain deopt & getter-on-deopt verification.

function readKey(obj, key) {
    return obj[key];
}

function testElemGetStub() {
    // 12 distinct shapes so site cell saturates into __bronze_elem_get_stub
    const proto = { protoVal: 777, get protoGetter() { return (this.a || 0) + 1000; } };
    const objs = [];
    for (let i = 0; i < 12; ++i) {
        const o = Object.create(proto);
        o["u" + i] = i;
        o.a = i * 3 + 1;
        o.b = i * 5 + 2;
        o[100 + i] = i * 11;
        o[200] = i + 50;
        objs.push(o);
    }
    // Overflow object (> 64 properties)
    const big = {};
    for (let i = 0; i < 72; ++i) big["p" + i] = i * 2;
    objs.push(big);
    // Dictionary object (`delete` triggers dictionary mode)
    const dict = { k0: 10, k1: 20, tmp: 99, 5: 55, 42: 420 };
    delete dict.tmp;
    dict.k2 = 30;
    objs.push(dict);

    let sum = 0;
    let undefs = 0;
    let strSum = 0;
    let iterOk = 0;
    const arr = [1, 2, 3];
    const keysStr = ["a", "b", "missing_key", "protoVal", "protoGetter"];
    for (let iter = 0; iter < 5000; ++iter) {
        const o = objs[iter % 12];
        const v1 = readKey(o, keysStr[iter % 5]);
        if (v1 === undefined) undefs++;
        else sum += v1;
        const v2 = readKey(o, 200);
        sum += v2;
        const v3 = readKey(o, 100 + (iter % 12));
        sum += v3;
        const vd = readKey(dict, (iter & 1) ? "k2" : 42);
        sum += vd;
        const vdm = readKey(dict, "nope");
        if (vdm === undefined) undefs++;
        const vb = readKey(big, "p70");
        sum += vb;
        const vs = readKey("hello", iter % 5);
        strSum += vs.charCodeAt(0);
        if (readKey(arr, Symbol.iterator) === Array.prototype[Symbol.iterator]) iterOk++;
    }
    // Boolean keys + OOB string + dict absent
    const boolObj = { true: 111, false: 222 };
    const bSum = readKey(boolObj, true) + readKey(boolObj, false);
    const strOob = readKey("hi", 99);
    return [sum, undefs, strSum, iterOk, bSum, String(strOob)].join("|");
}

const scratchA = { x: 0, y: 0 };
const scratchB = { x: 0, y: 0 };

function stepVec(p, q, r) {
    scratchA.x = 0;
    scratchA.y = 0;
    scratchA.x += p.x;
    scratchA.y += p.y;
    scratchB.x = -q.y;
    scratchB.y = q.x;
    scratchA.x += scratchB.x;
    scratchA.y += scratchB.y;
    // If `r` has a novel shape or getter here, guard exit MUST materialize
    // scratchA = p + (-q.y, q.x) and scratchB = (-q.y, q.x) before G runs!
    scratchB.x = -r.y;
    scratchB.y = r.x;
    scratchA.x -= scratchB.x;
    scratchA.y -= scratchB.y;
    return scratchA.x * 10 + scratchA.y;
}

function testGuardedDse() {
    let acc = 0;
    for (let i = 0; i < 5000; ++i) {
        const p = { x: (i & 7) + 1, y: (i & 3) + 2 };
        const q = { x: (i & 5) + 3, y: (i & 1) + 4 };
        const r = { x: 2, y: 1 };
        acc += stepVec(p, q, r);
    }
    // Novel shape on `r` triggers guard exit mid-chain
    const novelRes = stepVec({ x: 10, y: 20 }, { x: 3, y: 4 }, { z: 99, x: 5, y: 7 });
    const novelSnap = scratchA.x + "," + scratchA.y + "," + scratchB.x + "," + scratchB.y;
    // Getter on `r.y` reads `scratchA.x` and `scratchB.x` RIGHT on the deopt boundary!
    let observedA = -999;
    let observedB = -999;
    const getterR = {
        x: 3,
        get y() {
            observedA = scratchA.x;
            observedB = scratchB.x;
            return 2;
        }
    };
    const getterRes = stepVec({ x: 10, y: 20 }, { x: 3, y: 4 }, getterR);
    return [acc, novelRes, novelSnap, observedA, observedB, getterRes].join("|");
}

function vec2(x, y) { return { x, y }; }
function zeroVec2(out) { out.x = 0; out.y = 0; return out; }
function plusVec2(out, w) { out.x += w.x; out.y += w.y; return out; }
function crossNumVec2(out, w, v) {
    const nx = -w * v.y;
    const ny = w * v.x;
    out.x = nx;
    out.y = ny;
    return out;
}

const dv = vec2(0, 0);
const temp = vec2(0, 0);

function stepPlanck(vB, vcp) {
    zeroVec2(dv);
    plusVec2(dv, vB);
    plusVec2(dv, crossNumVec2(temp, 2, vcp.rB));
    plusVec2(dv, crossNumVec2(temp, 3, vcp.rA));
    return dv.x * 10 + dv.y;
}

function testPlanckScratchDse() {
    let acc = 0;
    const vB = { x: 5, y: 7 };
    const vcp = { rB: { x: 1, y: 2 }, rA: { x: 3, y: 4 } };
    for (let i = 0; i < 4000; ++i) acc += stepPlanck(vB, vcp);
    let seenDv = -999;
    const deoptVcp = {
        rB: {
            get x() {
                seenDv = dv.x;
                return dv.x + 100;
            },
            y: 3
        },
        rA: { x: 1, y: 1 }
    };
    const res = stepPlanck(vB, deoptVcp);
    return [acc, seenDv, res, dv.x + "," + dv.y].join("|");
}

console.log("elem:", testElemGetStub());
console.log("dse:", testGuardedDse());
console.log("planck:", testPlanckScratchDse());
