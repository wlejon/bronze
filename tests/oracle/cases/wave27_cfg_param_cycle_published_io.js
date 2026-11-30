'use strict';

// 1. Published GC-rooted instanceof cell:
//    - nursery-allocated constructors surviving minor/full GC mid-loop
//    - Ctor.prototype = ..., Ctor["prototype"] = ..., Object.defineProperty(Ctor, "prototype", ...)
//    - Object.defineProperty(Ctor, Symbol.hasInstance, ...), Ctor[Symbol.hasInstance] = ...
//    - getter-accessor [Symbol.hasInstance] invalidation after warming the cell
function publishedInstanceofSuite() {
  function makePair(tag) {
    function LocalCtor(v) { this.tag = tag; this.v = v; }
    return { Ctor: LocalCtor, inst: new LocalCtor(tag) };
  }

  // Allocate lots of short-lived objects between instanceof probes so local ctors
  // get evacuated/promoted by minor & full GC while cached in the site cell.
  const keep = makePair(7);
  let gcAcc = 0;
  for (let i = 0; i < 6000; i++) {
    const tmp = { a: i, b: i + 1, c: [i, i + 2] };
    if (keep.inst instanceof keep.Ctor) gcAcc += 1 + (tmp.a & 1);
    if (tmp instanceof keep.Ctor) gcAcc += 1000;
  }

  // Warm cell then mutate prototype via property write, bracket write, defineProperty
  function C1() {}
  const x1 = new C1();
  const r1Before = x1 instanceof C1;
  C1.prototype = { k: 1 };
  const r1AfterProp = x1 instanceof C1;

  function C2() {}
  const x2 = new C2();
  const r2Before = x2 instanceof C2;
  const protoKey = 'pro' + 'totype';
  C2[protoKey] = { k: 2 };
  const r2AfterElem = x2 instanceof C2;

  function C3() {}
  const x3 = new C3();
  const r3Before = x3 instanceof C3;
  Object.defineProperty(C3, 'prototype', { value: { k: 3 } });
  const r3AfterDef = x3 instanceof C3;

  // Symbol.hasInstance via writable inherited property + direct assignment, defineProperty, and getter accessor
  class Parent4 {}
  class Child4 extends Parent4 {}
  const x4 = new Child4();
  let c4True = 0;
  for (let i = 0; i < 10; i++) {
    if (i === 3) {
      Object.defineProperty(Parent4, Symbol.hasInstance, {
        value(o) { return o === x4 || o === x3; },
        writable: true,
        configurable: true
      });
    }
    if (i === 6) {
      Child4[Symbol.hasInstance] = () => false;
    }
    if (x4 instanceof Child4) c4True += (1 << i);
    if (x3 instanceof Child4) c4True += 10000;
  }

  function C5() {}
  const x5 = new C5();
  let c5True = 0;
  for (let i = 0; i < 8; i++) {
    if (i === 3) {
      Object.defineProperty(C5, Symbol.hasInstance, {
        value(o) { return o === x4; },
        configurable: true
      });
    }
    if (x5 instanceof C5) c5True++;
    if (x4 instanceof C5) c5True += 100;
  }

  function C6() {}
  const x6 = new C6();
  let getterHits = 0;
  let c6Ans = 0;
  for (let i = 0; i < 8; i++) {
    if (i === 4) {
      Object.defineProperty(C6, Symbol.hasInstance, {
        get() {
          getterHits++;
          return () => (getterHits & 1) === 0;
        },
        configurable: true
      });
    }
    if (x6 instanceof C6) c6Ans += (1 << i);
  }

  console.log('pubio:' + [
    gcAcc,
    r1Before ? 1 : 0, r1AfterProp ? 1 : 0,
    r2Before ? 1 : 0, r2AfterElem ? 1 : 0,
    r3Before ? 1 : 0, r3AfterDef ? 1 : 0,
    c4True, c5True, getterHits, c6Ans
  ].join(','));
}

// 2. Multi-block nested loop with loop-invariant variables passed through both
// inner & outer headers/latches to exercise self-loop and param-cycle elimination.
function nestedInvariantLoopSuite(nOuter, nInner, arr, flag) {
  let invA = (arr[0] + 17) | 0;
  let invB = (arr[1] + 29) | 0;
  let invC = (arr[2] + 43) | 0;
  let invD = (arr[3] + 61) | 0;
  let sum = 0;
  let i = 0;
  while (i < nOuter) {
    let j = 0;
    do {
      if ((i + j) % 19 === 0 && flag) {
        sum = (sum + invA + invB) | 0;
      } else {
        sum = (sum + ((invC ^ (i * 3 + j)) & 255)) | 0;
      }
      if ((sum & 3) === 0) {
        sum = (sum + arr[(j + invD) & 7]) | 0;
      }
      j++;
    } while (j < nInner);
    i++;
  }
  return sum;
}

publishedInstanceofSuite();
const buf = new Int32Array([5, 11, 19, 23, 31, 37, 41, 47]);
console.log('nest:' + nestedInvariantLoopSuite(25, 17, buf, true) + ':' +
            nestedInvariantLoopSuite(25, 17, buf, false));
