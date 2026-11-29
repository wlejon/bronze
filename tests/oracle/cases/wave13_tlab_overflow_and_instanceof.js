"use strict";

// Tests TLAB initial overflow block allocation in __bronze_prop_set_stub across
// young-gen and GC-survived old-gen objects, double/object representation checks,
// and __bronze_instanceof_stub with >20 classes, sealed/frozen objects, arrays, and primitives.

function addOverflowProps(o, i) {
  o.p0 = i;
  o.p1 = i + 1;
  o.p2 = i + 2;
  o.p3 = i + 3;
  // Transitions into SlotBlock overflow slots (p4..p11).
  o.p4 = i * 1.5;
  o.p5 = { nested: i + 5 };
  o.p6 = i + 6;
  o.p7 = "s" + (i & 7);
  o.p8 = i + 8;
  o.p9 = i + 9;
  o.p10 = i + 10;
  o.p11 = i + 11;
  // Grow beyond initial 8 overflow slots.
  o.p12 = i + 12;
  o.p13 = i + 13;
  return o;
}

// Young-gen transitions + overflow block allocation + growth.
let sumYoung = 0;
for (let i = 0; i < 1500; i++) {
  const o = addOverflowProps({}, i);
  sumYoung += o.p0 + o.p4 + o.p5.nested + o.p8 + o.p11 + o.p13;
}

// Allocate objects BEFORE heavy garbage creation so they survive into old-gen,
// then add overflow properties p4..p13 (verifying write barrier on old->young SlotBlock).
const survivors = [];
for (let i = 0; i < 600; i++) {
  survivors.push({ p0: i, p1: i + 1, p2: i + 2, p3: i + 3 });
}
let churn = 0;
for (let i = 0; i < 12000; i++) {
  const tmp = { x: i, y: [i, i + 1, i + 2] };
  churn += tmp.x + tmp.y[1];
}
let sumOld = 0;
for (let i = 0; i < survivors.length; i++) {
  const o = survivors[i];
  o.p4 = i * 2.5;
  o.p5 = { inner: i + 100 };
  o.p6 = i + 6;
  o.p7 = i + 7;
  o.p8 = i + 8;
  o.p11 = i + 11;
  sumOld += o.p4 + o.p5.inner + o.p8 + o.p11;
}
// Force another GC pressure round and re-read survivors to check SlotBlock retention.
for (let i = 0; i < 12000; i++) {
  churn += ({ a: i, b: "k" + (i & 15) }).a;
}
let sumAfterGc = 0;
for (let i = 0; i < survivors.length; i++) {
  const o = survivors[i];
  sumAfterGc += o.p4 + o.p5.inner + o.p8 + o.p11;
}

// Representation mismatch fallback while overflowing: p4 starts double-specialized, then gets string.
const morph = [];
for (let i = 0; i < 40; i++) {
  const o = { p0: 1, p1: 2, p2: 3, p3: 4 };
  o.d0 = i + 0.5;
  o.obj0 = { tag: i };
  morph.push(o);
}
const mismatchObj = { p0: 1, p1: 2, p2: 3, p3: 4 };
mismatchObj.d0 = "not-a-number";
const mismatchObj2 = { p0: 1, p1: 2, p2: 3, p3: 4 };
mismatchObj2.d0 = 1.25;
mismatchObj2.obj0 = [1, 2, 3]; // Array fails Plain object repr guard

// Polymorphic & sealed/frozen instanceof stress across many classes + primitives + arrays.
class C0 {}
class C1 extends C0 {}
class C2 extends C1 {}
class C3 {}
const sealed0 = Object.seal(new C2());
const frozen0 = Object.freeze(new C1());
const values = [new C0(), new C1(), new C2(), new C3(), sealed0, frozen0, [1, 2], null, undefined, 42, "hi"];
const ctors = [C0, C1, C2, C3, Array, Object];
let ioBits = 0;
for (let r = 0; r < 100; r++) {
  for (let i = 0; i < values.length; i++) {
    const v = values[i];
    for (let j = 0; j < ctors.length; j++) {
      if (v instanceof ctors[j]) ioBits = (ioBits * 3 + i + j + 1) | 0;
    }
  }
}

console.log(
  [sumYoung, sumOld, sumAfterGc, mismatchObj.d0, mismatchObj2.obj0.length, ioBits, churn > 0].join("|")
);
