"use strict";

// Tests mega_instanceof (32-bit hash & inst_shape key), epoch invalidation,
// Symbol.hasInstance, and cached own writable static writes on Function objects.

function makeHierarchy() {
  const ctors = [];
  class Root {
    constructor(v) { this.v = v; }
  }
  ctors.push(Root);
  for (let i = 0; i < 20; i++) {
    const Parent = ctors[i % 3];
    const Sub = class extends Parent {
      constructor(v) { super(v + i); this.tag = i; }
    };
    ctors.push(Sub);
  }
  return ctors;
}

const ctors = makeHierarchy();
const insts = ctors.map((C, i) => new C(i));

function testMegaInstanceof(arr) {
  let sum = 0;
  for (let round = 0; round < 30; round++) {
    for (let i = 0; i < arr.length; i++) {
      const obj = arr[i];
      const C = ctors[(i + round) % ctors.length];
      if (obj instanceof C) sum += (i + 1);
    }
    if ((42) instanceof ctors[0]) sum += 1000;
  }
  return sum;
}

const io1 = testMegaInstanceof(insts);

// Mutate prototype mid-run to verify epoch invalidation.
const Alt = function() {};
Object.setPrototypeOf(insts[0], Alt.prototype);
const io2 = (insts[0] instanceof Alt) + ":" + (insts[0] instanceof ctors[0]);

// Function static writable data property caching & edge semantics.
class StaticHolder {
  static _UpdateFlagSeed = 1;
}
StaticHolder.extra = 0.5;
StaticHolder.ref = { x: 1 };

function bumpStatics(n) {
  let total = 0;
  for (let i = 0; i < n; i++) {
    StaticHolder._UpdateFlagSeed = (StaticHolder._UpdateFlagSeed + 1) | 0;
    StaticHolder.extra = (i & 1) ? 1.5 : { boxed: i };
    StaticHolder.ref = { x: i };
    total += StaticHolder._UpdateFlagSeed;
  }
  return total + StaticHolder.ref.x;
}

const s1 = bumpStatics(150);

// Non-writable length/name/prototype and frozen/sealed static refusals.
let strictRefused = 0;
try { StaticHolder.name = "Nope"; } catch (e) { strictRefused += 1; }
try { StaticHolder.length = 99; } catch (e) { strictRefused += 2; }
Object.defineProperty(StaticHolder, "lockedStatic", { value: 7, writable: false, configurable: true });
try { StaticHolder.lockedStatic = 8; } catch (e) { strictRefused += 4; }
Object.freeze(StaticHolder);
try { StaticHolder._UpdateFlagSeed = 999; } catch (e) { strictRefused += 8; }

// Inherited static setter on base class must still run when setting Sub.s = v.
let setterRan = 0;
class BaseStatic {
  static set inheritedProp(v) { setterRan += v; }
}
class SubStatic extends BaseStatic {}
SubStatic.inheritedProp = 19;

console.log([io1, io2, s1, StaticHolder._UpdateFlagSeed, strictRefused, setterRan].join("|"));
