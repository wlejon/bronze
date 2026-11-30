'use strict';

// Wave 50 regression test:
// 1. Speculative PropAdd for ES2022 class fields & object literal defines (kWriteDefine)
// 2. Bounds-check-free ShapeHasOwn for slots < 16 & general fallback >= 16
// 3. Non-trapping kind load for is.typed_array LICM
// 4. O(1) boundName cache & proxy/non-proxy paths for Function.prototype.bind

let setterCalls = 0;

class BaseNode {
  contexts = [];
  state = null;
  flags = 0;
  skipKeys = null;
  parentPath = null;
  container = null;
  listKey = null;
  key = null;
  node = null;
  type = 'Ident';
  store = null;
  tag = 1;
  score = 1.5;
  label = 'base';
  shadowed = 10;
  ro = 99;

  constructor(hub, parent) {
    this.hub = hub;
    this.parent = parent;
  }
}

Object.defineProperty(BaseNode.prototype, 'shadowed', {
  set(v) {
    setterCalls++;
    this._bad = v;
  },
  configurable: true,
});
Object.defineProperty(BaseNode.prototype, 'ro', {
  value: 1,
  writable: false,
  configurable: true,
});

class SubNode extends BaseNode {
  extra = 7;
  extraScore = 2.25;
  constructor(hub, parent, extra) {
    super(hub, parent);
    this.extra = extra;
  }
}

class WrapperBase {
  constructor(s) {
    return new String(s);
  }
}

class CustomString extends WrapperBase {
  extraField = 42;
}

function makeObjLiteral(a, b, k, v) {
  return { a, b, ['dyn_' + k]: v, ro: 3 };
}

function testClassFields() {
  let sum = 0;
  for (let i = 0; i < 60; i++) {
    const n = new BaseNode(i, null);
    n.score += 0.5;
    const s = new SubNode(n, n.hub, i & 7);
    s.extraScore += 1.5;
    const cs = new CustomString('hello');
    const lit = makeObjLiteral(i, 'x', i & 1, i * 2);
    sum += n.tag + n.score + n.shadowed + n.ro + s.extra + s.extraScore + cs.length + cs.extraField + lit.ro;
  }
  return `${Math.round(sum)}:${setterCalls}`;
}

function readLowSlots(o) {
  return (o.a || 0) + (o.b || 0) + (o.x !== undefined ? 1 : 0);
}

function readHighAndRo(o) {
  return (o.s16 || 0) + (o.s17 || 0) + (o.s18 || 0) + (o.s19 || 0);
}

function writePoly(o, v) {
  o.a = v;
  o.s17 = v + 0.5;
  return o.a + o.s17;
}

function testSlotKeys() {
  // > 4 distinct shapes with low slots (< 16), double slots, read-only, absent, and high slots (>= 16)
  const makeBig = (kind, base) => {
    const o = {};
    if (kind === 0) { o.a = base; o.b = 1.5; }
    else if (kind === 1) { o.pad1 = 0; o.a = base; o.b = 2.5; }
    else if (kind === 2) { o.pad1 = 0; o.pad2 = 0; o.a = base; o.b = 3.5; o.x = 1; }
    else if (kind === 3) { Object.defineProperty(o, 'a', { value: base, writable: false, enumerable: true, configurable: true }); o.b = 4.5; }
    else if (kind === 4) { o.pad1 = 1; o.pad2 = 2; o.pad3 = 3; o.a = base; o.b = 5; }
    else { o.z = 9; o.a = base; o.b = 6.5; }
    for (let i = 0; i < 16; i++) o['p' + i] = i;
    o.s16 = base + 1;
    o.s17 = base + 2.5;
    o.s18 = base + 3;
    o.s19 = base + 4;
    return o;
  };
  const objs = [0, 1, 2, 3, 4, 5].map((k) => makeBig(k, k + 1));
  let total = 0;
  for (let i = 0; i < 80; i++) {
    const obj = objs[i % objs.length];
    total += readLowSlots(obj) + readHighAndRo(obj);
    if ((i % objs.length) !== 3) {
      total += writePoly(obj, (i & 7) + 1.25);
    }
  }
  return Math.round(total * 10);
}

function testTypedArrayLoop() {
  const out = new Uint8Array(64);
  const ints = new Int32Array(64);
  for (let rep = 0; rep < 30; rep++) {
    for (let i = 0; i < out.length; i++) {
      if ((i & 1) === 0) {
        out[i] = (i * 3 + rep) & 255;
      } else {
        out[i] = (i + rep) & 255;
      }
      ints[i] = out[i] + i;
    }
  }
  let acc = 0;
  for (let i = 0; i < 64; i++) acc += out[i] + ints[i];
  return acc;
}

function testBind() {
  const m = {
    fn_0(x, y, z) { return this.base + x + y + z; },
    fn_1(x, y, z) { return this.base + x + y + z; },
    fn_2(x, y, z) { return this.base + x + y + z; },
    fn_3(x, y, z) { return this.base + x + y + z; },
    fn_4(x, y, z) { return this.base + x + y + z; },
    fn_5(x, y, z) { return this.base + x + y + z; },
    fn_6(x, y, z) { return this.base + x + y + z; },
    fn_7(x, y, z) { return this.base + x + y + z; },
    fn_8(x, y, z) { return this.base + x + y + z; },
    fn_9(x, y, z) { return this.base + x + y + z; },
    fn_10(x, y, z) { return this.base + x + y + z; },
    fn_11(x, y, z) { return this.base + x + y + z; },
    fn_12(x, y, z) { return this.base + x + y + z; },
    fn_13(x, y, z) { return this.base + x + y + z; },
    fn_14(x, y, z) { return this.base + x + y + z; },
    fn_15(x, y, z) { return this.base + x + y + z; },
    fn_16(x, y, z) { return this.base + x + y + z; },
    fn_17(x, y, z) { return this.base + x + y + z; },
    fn_18(x, y, z) { return this.base + x + y + z; },
    fn_19(x, y, z) { return this.base + x + y + z; },
    fn_20(x, y, z) { return this.base + x + y + z; },
    fn_21(x, y, z) { return this.base + x + y + z; },
    fn_22(x, y, z) { return this.base + x + y + z; },
    fn_23(x, y, z) { return this.base + x + y + z; },
    fn_24(x, y, z) { return this.base + x + y + z; },
    fn_25(x, y, z) { return this.base + x + y + z; },
    fn_26(x, y, z) { return this.base + x + y + z; },
    fn_27(x, y, z) { return this.base + x + y + z; },
    fn_28(x, y, z) { return this.base + x + y + z; },
    fn_29(x, y, z) { return this.base + x + y + z; },
    fn_30(x, y, z) { return this.base + x + y + z; },
    fn_31(x, y, z) { return this.base + x + y + z; },
    fn_32(x, y, z) { return this.base + x + y + z; },
    fn_33(x, y, z) { return this.base + x + y + z; },
    fn_34(x, y, z) { return this.base + x + y + z; },
    fn_35(x, y, z) { return this.base + x + y + z; },
    fn_36(x, y, z) { return this.base + x + y + z; },
    fn_37(x, y, z) { return this.base + x + y + z; },
    fn_38(x, y, z) { return this.base + x + y + z; },
    fn_39(x, y, z) { return this.base + x + y + z; },
    fn_40(x, y, z) { return this.base + x + y + z; },
    fn_41(x, y, z) { return this.base + x + y + z; },
    fn_42(x, y, z) { return this.base + x + y + z; },
    fn_43(x, y, z) { return this.base + x + y + z; },
    fn_44(x, y, z) { return this.base + x + y + z; },
  };
  const fns = Object.values(m);
  const obj = { base: 100 };
  let acc = 0;
  for (let round = 0; round < 3; round++) {
    for (let i = 0; i < fns.length; i++) {
      const b1 = fns[i].bind(obj, i & 7);
      const b2 = b1.bind({ base: 999 }, 2);
      acc += b2(3);
      if (round === 2 && i === 0) {
        acc += b1.name === 'bound fn_0' ? 10 : -1;
        acc += b1.length === 2 ? 20 : -1;
        acc += b2.name === 'bound bound fn_0' ? 30 : -1;
        acc += b2.length === 1 ? 40 : -1;
      }
    }
  }
  function targetFn(a, b, c) {
    return this.base + a + b + c;
  }
  const p = new Proxy(targetFn, {
    get(t, prop, r) {
      if (prop === 'length') return 5;
      if (prop === 'name') return 'proxiedTarget';
      return Reflect.get(t, prop, r);
    },
  });
  const bp = p.bind(obj, 10, 20);
  acc += bp(5) + (bp.name === 'bound proxiedTarget' ? 50 : -1) + (bp.length === 3 ? 60 : -1);
  return acc;
}

console.log(testClassFields(), testSlotKeys(), testTypedArrayLoop(), testBind());
