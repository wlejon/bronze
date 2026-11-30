"use strict";

// Wave 16 oracle test:
// 1. Overflow-check + arithmetic fusion across loop switch & 0x7fffffff overflow edge.
// 2. Partial inline-slot & FunctionHeader GC tracing across allocation churn
//    (0, 1, 3, 12, 16 props, double slots, accessors, Map/Set internal slots, closures, dicts).
// 3. Bare-array [Symbol.iterator] inline stub, expando override, Array subclass,
//    Object.setPrototypeOf, for..of & [...arr], plus Array.prototype.values identity after GC.
// 4. BigInt uninitialized leaf alloc & multi-limb copies (0..12 limbs, Int64 conversions).
// 5. __bronze_instanceof_stub without callee-saved spill across mono/mega/array/primitive paths.

function testOverflowLoop(start, n) {
  let steps = start | 0;
  let acc = 0;
  for (let i = 0; i < n; i++) {
    const op = i & 3;
    if (op === 0) acc = (acc + 7) | 0;
    else if (op === 1) acc = (acc ^ (steps + 13)) | 0;
    else if (op === 2) acc = (acc - (i * 3)) | 0;
    else acc = (acc + (steps & 255)) | 0;
    steps = (steps + 1) | 0;
  }
  return (steps | 0) + ":" + acc;
}

function testOverflowEdge() {
  let s = 0x7ffffffc;
  const seen = [];
  for (let i = 0; i < 8; i++) {
    seen.push(s);
    s = s + 1;
  }
  return seen.join(",");
}

function makeClosure(tag) {
  let state = tag;
  return function inner(delta) {
    state = (state + delta) | 0;
    return state;
  };
}

function testGcLayoutsUnderChurn() {
  const m = new Map();
  const s = new Set();
  const closures = [];
  let check = 0;

  for (let i = 0; i < 4000; i++) {
    const o0 = {};
    const o1 = { a: { v: i } };
    const o3 = { x: i + 0.5, y: { nested: i }, z: "s" + (i & 15) };
    const o12 = {
      p0: i, p1: i + 1, p2: i + 2.5, p3: { q: i },
      p4: "k" + (i & 7), p5: i + 5, p6: i + 6, p7: i + 7,
      p8: i + 8, p9: i + 9, p10: i + 10, p11: i + 11,
    };
    const o16 = {
      k0: 0, k1: 1, k2: 2, k3: 3, k4: 4, k5: 5, k6: 6, k7: 7,
      k8: 8, k9: 9, k10: 10, k11: 11, k12: 12, k13: 13, k14: { v: i }, k15: "tail",
    };
    const accObj = {
      _v: i,
      get val() { return this._v + 1; },
      set val(v) { this._v = v; },
    };
    accObj.val = i * 2;

    const dictObj = { a: i, b: { hold: i + 1 }, c: i + 2 };
    delete dictObj.a;

    if ((i & 31) === 0) {
      m.set("k" + (i & 63), o3);
      s.add(o1.a);
      closures.push(makeClosure(i));
    }
    check = (check + o1.a.v + Math.trunc(o3.x) + o12.p3.q + o16.k14.v + accObj.val + dictObj.b.hold + Object.keys(o0).length) | 0;
  }

  let fnSum = 0;
  for (let i = 0; i < closures.length; i++) {
    fnSum = (fnSum + closures[i](3)) | 0;
  }
  return [check, m.size, s.size, closures.length, fnSum].join(",");
}

function testArrayIterator() {
  const a1 = [10, 20, 30, 40];
  let sum1 = 0;
  for (const x of a1) sum1 += x;

  const spread = [...a1];
  const fnBefore = a1[Symbol.iterator];

  // Force allocations to move Array.prototype.values if young.
  let churn = 0;
  for (let i = 0; i < 6000; i++) {
    const tmp = [i, i + 1];
    churn += tmp[0];
  }

  const a2 = [1, 2, 3];
  const fnAfter = a2[Symbol.iterator];
  const sameAsProtoValues = (fnBefore === fnAfter) && (fnAfter === Array.prototype.values);
  let sumAfter = 0;
  for (const x of a2) sumAfter += x;

  // Expando override on own array.
  const ownOverride = [1, 2];
  ownOverride[Symbol.iterator] = function() {
    let idx = 0;
    const vals = [100, 200];
    return { next() { return idx < vals.length ? { value: vals[idx++], done: false } : { value: undefined, done: true }; } };
  };
  let sumOwn = 0;
  for (const x of ownOverride) sumOwn += x;

  // Subclass override.
  class SubArr extends Array {
    [Symbol.iterator]() {
      let idx = this.length - 1;
      const self = this;
      return { next() { return idx >= 0 ? { value: self[idx--], done: false } : { value: undefined, done: true }; } };
    }
  }
  const sub = new SubArr(5, 6, 7);
  const subOrder = [...sub].join("-");

  // Object.setPrototypeOf override.
  const protoArr = [9, 8];
  const customProto = Object.create(Array.prototype);
  customProto[Symbol.iterator] = function() {
    let i = 0;
    return { next() { return i++ === 0 ? { value: 777, done: false } : { value: undefined, done: true }; } };
  };
  Object.setPrototypeOf(protoArr, customProto);
  let sumProto = 0;
  for (const x of protoArr) sumProto += x;

  return [sum1, spread.length, churn & 0xff, sameAsProtoValues, sumAfter, sumOwn, subOrder, sumProto].join(",");
}

function testBigInts() {
  const zero = 0n;
  const one = 1n;
  const neg = -1234567890123456789n;
  const b2 = (1n << 96n) + 0x123456789abcdef0n;
  const b4 = (1n << 255n) - 19n;
  const b8 = b4 * b4 + b2;
  const b12 = (b8 << 256n) ^ ((1n << 700n) + 42n);
  const div = b12 / b4;
  const mod = b12 % b4;
  const fromI64 = BigInt(-9223372036854775808n) + BigInt(0) + BigInt(-0);
  const acc = (zero + one + neg + (b8 & 0xffffffffffffffffn) + div + mod + fromI64);
  return (acc % 1000000007n).toString();
}

function testInstanceofAll() {
  const classes = [];
  class Base { constructor(x) { this.x = x; } }
  classes.push(Base);
  for (let i = 0; i < 22; i++) {
    const P = classes[i % 4];
    const C = class extends P {};
    classes.push(C);
  }
  const objs = classes.map((C, i) => new C(i));
  objs.push([1, 2]);
  objs.push(123);
  objs.push("str");

  let acc = 0;
  for (let r = 0; r < 20; r++) {
    for (let i = 0; i < objs.length; i++) {
      const o = objs[i];
      const C = classes[(i + r) % classes.length];
      if (o instanceof C) acc += (i + 1);
      if (o instanceof Array) acc += 100;
    }
  }
  return acc;
}

const r1 = testOverflowLoop(100, 1200);
const r2 = testOverflowLoop(200, 5000);
const r3 = testOverflowEdge();
const r4 = testGcLayoutsUnderChurn();
const r5 = testArrayIterator();
const r6 = testBigInts();
const r7 = testInstanceofAll();

console.log([r1, r2, r3, r4, r5, r6, r7].join("|"));
