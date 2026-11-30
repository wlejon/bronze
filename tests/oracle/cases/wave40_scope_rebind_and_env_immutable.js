'use strict';

// Wave 40 regression test: scope-aware shadowing in getDeeplyAssignedNames /
// getDeeplyReboundNames and outer-scope immutability in closures/methods.

// 1. Module-level var/let/class shared across closures while unrelated functions
// use parameters, locals, catch params, and for-let variables with the SAME names.
var vA = { x: 1, y: 2 };
let scratch = { x: 10, y: 20 };
class VecBox {
  constructor(v) {
    this.v = v;
  }
  addToScratch(scale) {
    scratch.x += this.v.x * scale;
    scratch.y += this.v.y * scale;
    return scratch.x + scratch.y;
  }
}

function unrelatedShadowed(vA, scratch, VecBox) {
  let acc = vA + scratch;
  try {
    if (acc < 0) throw new Error('neg');
  } catch (lateX) {
    acc += lateX ? 1 : 0;
  }
  for (let vA = 0; vA < 4; vA++) {
    var scratch = vA * 2;
    acc += scratch;
  }
  return acc + (typeof VecBox === 'number' ? VecBox : 0);
}

// Nested function expression owning its own name + destructuring param shadowing
const fExpr = function vA(b) {
  if (b > 0) return vA(b - 1) + b;
  const { scratch } = { scratch: 5 };
  return scratch;
};

let case1 = 0;
const box = new VecBox(vA);
for (let i = 0; i < 300; i++) {
  case1 += box.addToScratch(1) + unrelatedShadowed(i, i + 1, i + 2);
}
case1 += fExpr(4);

// 2. Actual rebinds from sibling closure, param default, for-var-of, loop var, duplicate var.
let siblingB = { tag: 'old' };
function mutateSibling() {
  siblingB = { tag: 'new' };
}
function testSiblingRebind() {
  const before = siblingB.tag;
  mutateSibling();
  const after = siblingB.tag;
  return before + ':' + after;
}

let paramDefaultOuter = 1;
function withParamDefaultRebind(x = (paramDefaultOuter = 77)) {
  var paramDefaultOuter = 99;
  return x + paramDefaultOuter;
}
function readParamDefaultOuter() {
  return paramDefaultOuter;
}
const pdrBefore = readParamDefaultOuter();
const pdrCall = withParamDefaultRebind();
const pdrAfter = readParamDefaultOuter();

var loopVar = 100;
function readLoopVar() {
  return loopVar;
}
let loopVarTrace = '' + readLoopVar();
for (let i = 0; i < 3; i++) {
  var loopVar = i + 10;
  loopVarTrace += ',' + readLoopVar();
}

var forOfVar = 'init';
function readForOfVar() {
  return forOfVar;
}
let forOfTrace = readForOfVar();
for (var forOfVar of ['a', 'b', 'c']) {
  forOfTrace += '-' + readForOfVar();
}
forOfTrace += '-' + readForOfVar();

var dupVar = 1;
function readDupVar() {
  return dupVar;
}
const dupBefore = readDupVar();
var dupVar = 2;
const dupAfter = readDupVar();

// 3. Reading a module-level var BEFORE and AFTER its top-level initialization
// (guards against freezing lateX at undefined if readLateX is inlined into top level).
function readLateX() {
  return lateX;
}
const lateBefore = String(readLateX());
var lateX = 42;
const lateAfter = String(readLateX());

// 4. Generator yielding across top-level var initialization / rebind.
var genState = 'phase0';
function* genReader() {
  yield genState;
  yield genState;
  yield lateX;
}
const g = genReader();
const g0 = g.next().value;
genState = 'phase1';
const g1 = g.next().value;
const g2 = g.next().value;

console.log(
  case1,
  testSiblingRebind(),
  pdrBefore + ':' + pdrCall + ':' + pdrAfter,
  loopVarTrace,
  forOfTrace,
  dupBefore + ':' + dupAfter,
  lateBefore + ':' + lateAfter,
  g0 + ':' + g1 + ':' + g2
);
