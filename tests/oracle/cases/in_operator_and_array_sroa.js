// Regression test for Wave 136 optimizer & lowering paths:
// 1. Mixed Float32Array + dense Array constant-index reads + class static method
//    returning fresh 6-element arrays (intermediate array SROA/sinking).
// 2. Hole-free ArrayLiteral ElemLoad forwarding + single-unknown IsNumber guard
//    rewrite with a trailing non-Number deopt.
// 3. Object.create(base) prototype-cloned PropSlotRead across 8 distinct shapes
//    plus inherited prototype fallback.
// 4. 4-site inlined `k in o ? o[k] : def` (Op::In / Op::ElemGet cell dedup),
//    mid-loop Object.prototype mutation/deletion, new String, Proxy has trap,
//    and holey arrays.
// 5. Deep 5-level class hierarchy + 20 leaf subclasses instanceof chains
//    (inline cell + mega_instanceof + primitive false + Symbol.hasInstance).

class Util {
  static transform(m1, m2) {
    return [
      m1[0] * m2[0] + m1[2] * m2[1],
      m1[1] * m2[0] + m1[3] * m2[1],
      m1[0] * m2[2] + m1[2] * m2[3],
      m1[1] * m2[2] + m1[3] * m2[3],
      m1[0] * m2[4] + m1[2] * m2[5] + m1[4],
      m1[1] * m2[4] + m1[3] * m2[5] + m1[5],
    ];
  }
}

function testMixedArrayAndSroa() {
  const f32 = new Float32Array([1, 0, 0, 1, 2, 3]);
  const arr = [2, 0.5, -0.5, 2, 1, -1];
  const tsm = [0.5, 0, 0, 0.5, 10, 20];
  let acc = 0;
  for (let i = 0; i < 600; i++) {
    const src = (i & 1) === 0 ? f32 : arr;
    const inner = Util.transform(src, tsm);
    const out = Util.transform(arr, inner);
    acc += out[0] + out[4] + out[5];
  }
  console.log("mixed_sroa:", Math.round(acc * 100));
}

function makeAndRead(x) {
  const a = [1, 2, x, 4, 5, 6];
  return a[0] + a[2] + a[5];
}

function testArrayLitForwardAndDeopt() {
  let sum = 0;
  for (let i = 0; i < 500; i++) {
    sum += makeAndRead(i);
  }
  const deoptVal = makeAndRead("x");
  console.log("array_lit:", sum, deoptVal);
}

function testProtoClonedSlotRead() {
  const base = { tag: 7, fallback: 42 };
  const clones = [];
  for (let i = 0; i < 8; i++) {
    const c = Object.create(base);
    if (i > 0) c.tag = 10 + i;
    c["p" + i] = i;
    clones.push(c);
  }
  function readTag(o) {
    return o.tag + o.fallback;
  }
  let sum = 0;
  for (let i = 0; i < 800; i++) {
    sum += readTag(clones[i & 7]);
  }
  console.log("proto_clone:", sum);
}

function getArg(aArgs, aName, aDefaultValue) {
  if (aName in aArgs) {
    return aArgs[aName];
  } else if (arguments.length === 3) {
    return aDefaultValue;
  } else {
    return -1;
  }
}

function testInOperatorCells() {
  const objs = [
    { source: 1, name: 2, original: 3, generated: 4 },
    { source: 5, original: 6, generated: 7 },
    { generated: 8 },
    { source: 9, name: 10, extra: 11, generated: 12 },
  ];
  let total = 0;
  for (let i = 0; i < 400; i++) {
    const o = objs[i & 3];
    total += getArg(o, "source", 0);
    total += getArg(o, "name", 0);
    total += getArg(o, "original", 0);
    total += getArg(o, "generated", 0);
    if (i === 200) {
      Object.prototype.name = 100;
    } else if (i === 300) {
      delete Object.prototype.name;
    }
  }
  const s = new String("abc");
  const strChecks = [0 in s, 2 in s, 3 in s, "length" in s];
  const holey = [10, , 30];
  const holeChecks = [0 in holey, 1 in holey, 2 in holey, 3 in holey];
  let trapCalls = 0;
  const p = new Proxy({ a: 1 }, {
    has(target, prop) {
      trapCalls++;
      return prop === "magic" || prop in target;
    }
  });
  const proxyChecks = ["a" in p, "magic" in p, "nope" in p, trapCalls];
  console.log("in_op:", total, strChecks.join(","), holeChecks.join(","), proxyChecks.join(","));
}

class N0 {}
class N1 extends N0 {}
class N2 extends N1 {}
class N3 extends N2 {}
class N4 extends N3 {}
class L0 extends N4 {}
class L1 extends N4 {}
class L2 extends N4 {}
class L3 extends N4 {}
class L4 extends N4 {}
class L5 extends N3 {}
class L6 extends N3 {}
class L7 extends N3 {}
class L8 extends N2 {}
class L9 extends N2 {}
class L10 extends N1 {}
class L11 extends N1 {}
class L12 extends N0 {}
class L13 extends N0 {}
class L14 extends N4 {}
class L15 extends N4 {}
class L16 extends N3 {}
class L17 extends N2 {}
class L18 extends N1 {}
class L19 extends N0 {}

function classify(x) {
  if (x instanceof L0) return 1;
  if (x instanceof N4) return 2;
  if (x instanceof N3) return 3;
  if (x instanceof N2) return 4;
  if (x instanceof N1) return 5;
  if (x instanceof N0) return 6;
  return 0;
}

function testInstanceofChains() {
  const ctors = [
    L0, L1, L2, L3, L4, L5, L6, L7, L8, L9,
    L10, L11, L12, L13, L14, L15, L16, L17, L18, L19,
  ];
  const items = ctors.map((C, idx) => {
    const inst = new C();
    inst["f" + (idx % 5)] = idx;
    return inst;
  });
  items.push(42, "str", null, undefined, true, {});
  let score = 0;
  for (let r = 0; r < 100; r++) {
    for (let i = 0; i < items.length; i++) {
      score += classify(items[i]);
    }
  }
  const Custom = {
    [Symbol.hasInstance](v) {
      return typeof v === "number" && v > 10;
    }
  };
  let customHits = 0;
  for (let i = 0; i < 20; i++) {
    if (i instanceof Custom) customHits++;
  }
  console.log("instanceof:", score, customHits);
}

testMixedArrayAndSroa();
testArrayLitForwardAndDeopt();
testProtoClonedSlotRead();
testInOperatorCells();
testInstanceofChains();
