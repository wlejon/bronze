'use strict';

// 1. Polymorphic property reads & writes hitting ways 0..3, mega_prop hit/miss,
// secondary-way promote, mega relatch, property-add transitions (double/object/boxed),
// own & prototype getters/setters, write barriers on young/old objects, string receivers.
function polyPropAndMethodSuite() {
  class Base {
    constructor(x) {
      this._v = x;
      this.count = 0;
    }
    get scaled() { return this._v * 2; }
    set scaled(v) { this._v = (v / 2) | 0; }
    compute(k) { return (this._v + k) | 0; }
  }

  // Create 10 distinct shapes sharing Base prototype plus own fields and methods
  const shapes = [];
  for (let s = 0; s < 10; s++) {
    const o = new Base(s + 1);
    for (let k = 0; k <= s; k++) {
      o['f' + k] = k + s;
    }
    o.v = s * 1.5;      // double-repr slot on some shapes, or boxed
    o.ref = null;
    shapes.push(o);
  }
  // Add an instance with an own getter/setter accessor
  const accObj = new Base(9);
  Object.defineProperty(accObj, 'v', {
    get() { return this._v + 100; },
    set(x) { this._v = x - 10; },
    enumerable: true,
    configurable: true
  });
  shapes.push(accObj);

  // Builder function testing inline property-add transitions across boxed, double, object slots
  function buildItem(i) {
    const o = {};
    o.tag = i & 7;                  // boxed/int
    o.score = i + 0.5;              // double slot
    o.child = { id: i };            // object slot + write barrier
    o.child = { id: i + 1, big: i * 2 }; // overwrite with young object
    if ((i & 3) === 0) o.extra = 'str';
    return o;
  }

  let acc = 0;
  for (let round = 0; round < 350; round++) {
    const idx = round % shapes.length;
    const obj = shapes[idx];
    // Monomorphic/polymorphic/mega property get + set + method call
    const v0 = obj.v;
    obj.v = (round & 7) === 0 ? (v0 + 0.25) : (v0 + 1);
    acc = (acc + (obj.v | 0) + obj.scaled + obj.compute(round & 3)) | 0;
    obj.scaled = (round & 15) + 4;
    if ((round & 31) === 0) {
      obj.ref = { round }; // write barrier (possibly old -> young)
      acc = (acc + obj.ref.round) | 0;
    }
    // String property read & method call via intrinsic shape
    const s = (round & 1) ? 'hello' : 'world!!';
    acc = (acc + s.length + s.charCodeAt(1)) | 0;

    // Exotic Array & Number method calls via method IC
    const arr = [10, 20, round & 7];
    acc = (acc + arr.indexOf(round & 7) + (round & 3).toString().length) | 0;

    const item = buildItem(round);
    acc = (acc + item.tag + (item.score | 0) + item.child.id) | 0;
  }

  // Test 2/3-shape secondary-way promotion threshold (> BRONZE_ABI_IC_SET_MEGA_RELATCH)
  const twoA = { x: 1, a: 1 };
  const twoB = { x: 2, b: 1 };
  let sum2 = 0;
  for (let i = 0; i < 300; i++) {
    const o = (i & 1) ? twoA : twoB;
    o.x = i;
    sum2 = (sum2 + o.x) | 0;
  }

  console.log('wave28:' + acc + ':' + sum2);
}

// 2. Tight nested loop exercising inverted backedge interrupt poll + cold exit layout
function tightPollSuite() {
  let a = 1;
  let b = 2;
  let c = 3;
  for (let i = 0; i < 20000; i++) {
    a = (a + (b ^ i)) | 0;
    b = (b + (c & 255)) | 0;
    if (i === 19999) c = (c + 7) | 0;
  }
  return (a + b + c) | 0;
}

polyPropAndMethodSuite();
console.log('poll:' + tightPollSuite());
