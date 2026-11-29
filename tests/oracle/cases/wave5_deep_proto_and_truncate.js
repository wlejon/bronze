// 6-level class hierarchy (tests kMaxWalk = 8, kMaxMemberDataDepth = 8),
// frozen dictionary receiver member calls, polymorphic instanceof across >8
// leaf classes, and non-NUMBERS array .length truncation + hole clearing + GC.
class L0 {
  get tag() { return this.baseTag; }
  bump(x) { return this.v + x; }
}
L0.prototype.sharedConst = 7;

class L1 extends L0 {}
class L2 extends L1 {}
class L3 extends L2 {}
class L4 extends L3 {}
class L5 extends L4 {}
class L6 extends L5 {
  constructor(v, baseTag) {
    super();
    this.v = v;
    this.baseTag = baseTag;
  }
}

function walkGettersAndData(o, d) {
  return o.tag + o.bump(d) + o.sharedConst;
}

const inst6 = new L6(10, 5);
let sumDeep = 0;
for (let i = 0; i < 200; ++i) {
  sumDeep += walkGettersAndData(inst6, i & 3);
}
console.log('deep6', sumDeep);

// Frozen dictionary receiver calling inherited prototype method + reading inherited data.
class FrozenBox {
  constructor(x, y) {
    this.x = x;
    this.y = y;
    Object.freeze(this);
  }
  dot(other) {
    return this.x * other.x + this.y * other.y;
  }
}
FrozenBox.prototype.scale = 3;

const fb1 = new FrozenBox(2, 5);
const fb2 = new FrozenBox(4, 1);
let frozenSum = 0;
for (let i = 0; i < 200; ++i) {
  frozenSum += fb1.dot(fb2) + fb1.scale;
}
console.log('frozenBox', frozenSum);

// Polymorphic instanceof across 12 distinct leaf classes against L0.
class A extends L0 {}
class B extends L1 {}
class C extends L2 {}
class D extends L3 {}
class E extends L4 {}
class F extends L5 {}
class G {}
class H extends G {}
class I extends G {}
class J extends G {}

const ioItems = [new A(), new B(), new C(), new D(), new E(), new F(), new G(), new H(), new I(), new J(), inst6, {}, null, 42];
function checkIo(xs) {
  let c = 0;
  for (let i = 0; i < xs.length; ++i) {
    if (xs[i] instanceof L0) c++;
  }
  return c;
}
let ioTotal = 0;
for (let k = 0; k < 200; ++k) ioTotal += checkIo(ioItems);
console.log('ioTotal', ioTotal);

// Non-NUMBERS bare array .length truncation (must clear truncated slots to holes).
const objArr = [{ k: 1 }, { k: 2 }, { k: 3 }, { k: 4 }, { k: 5 }];
for (let k = 0; k < 100; ++k) {
  objArr.push({ k });
  objArr.length = 2;
}
// Regrowing MUST expose undefined (holes), not stale objects!
objArr.length = 5;
console.log('trunc', objArr[0].k, objArr[1].k, objArr[2], objArr[3], objArr[4], 2 in objArr, 4 in objArr);

// Shrink to 0 on object array, push after shrink, and GC stress.
const workArr = [];
for (let r = 0; r < 300; ++r) {
  for (let j = 0; j < 20; ++j) workArr.push({ v: r + j });
  workArr.length = 0;
}
workArr.length = 3;
console.log('zeroTrunc', workArr.length, workArr[0], 0 in workArr);
