'use strict';

// Wave 44 regression test: ModuleAliasInfo (distinct module-env fresh alloc
// slots & fresh-alloc-returning factory functions) + aliasing negative cases.

function makeVec(x, y) {
  return { x: x || 0, y: y || 0 };
}

// 1. Distinct module-level scratch vectors interleaved in a hot loop.
const vA = makeVec(1, 2);
const vB = makeVec(3, 4);
const dv = makeVec(0, 0);
const tmp = makeVec(0, 0);

function stepScratch(n, k) {
  let acc = 0;
  for (let i = 0; i < n; i++) {
    dv.x = vA.x + i + k;
    dv.y = vA.y - k;
    tmp.x = vB.x * 2;
    tmp.y = vB.y + 1;
    // Dead store on tmp.x before second write only observable if dv doesn't alias tmp
    tmp.x = dv.x + tmp.x;
    acc += dv.x + dv.y + tmp.x + tmp.y;
  }
  return acc;
}

// 2. Negative case (MUST STILL ALIAS): two module vars aliasing the same object.
const sharedObj = makeVec(5, 6);
const alias1 = sharedObj;
const alias2 = sharedObj;

function readThroughAlias(n) {
  let s = 0;
  for (let i = 0; i < n; i++) {
    alias1.x = i;
    s += alias2.x + alias1.y;
    alias2.x = i + 10;
    s += alias1.x;
  }
  return s;
}

// 3. Negative case (MUST STILL ALIAS): reassigned module-level `let`.
const firstBox = makeVec(10, 20);
const secondBox = makeVec(30, 40);
let mutableRef = firstBox;

function swapRef() {
  mutableRef = mutableRef === firstBox ? secondBox : firstBox;
}

function testMutableAlias(iters) {
  let total = 0;
  for (let i = 0; i < iters; i++) {
    mutableRef.x = i + 1;
    firstBox.x = i + 100;
    total += mutableRef.x + secondBox.x;
    if ((i & 3) === 3) swapRef();
  }
  return total;
}

// 4. Direct call to fresh-alloc factory inside hot loop alongside existing object stores.
function freshInsideLoop(outObj, n) {
  let s = 0;
  for (let i = 0; i < n; i++) {
    const f = makeVec(i, i + 1);
    outObj.x = 77;
    s += f.x + f.y + outObj.x;
  }
  return s;
}

let r1 = 0, r2 = 0, r3 = 0, r4 = 0;
for (let k = 0; k < 200; k++) {
  r1 += stepScratch(10, k & 7);
  r2 += readThroughAlias(8);
  r3 += testMutableAlias(12);
  r4 += freshInsideLoop(vB, 6);
}

console.log(r1, r2, r3, r4);
