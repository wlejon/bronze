'use strict';

// 1. Shape-disjoint load forwarding & LICM vs same-shape aliasing
function shapeAliasLoop(contacts, body, n) {
  let acc = 0;
  for (let i = 0; i < n; i++) {
    const c = contacts[i % contacts.length];
    // Mutating c (ContactShape) must not clobber body.x/y (BodyShape),
    // nor inner VectorShape instances when shapes are disjoint.
    const rA = c.rA;
    const rB = c.rB;
    const before = body.vx + body.vy;
    c.impulse += rA.x * 0.5 + body.vx;
    rA.x = rA.x + 0.25;
    rB.y = rB.y - 0.125;
    const after = body.vx + body.vy + body.vx;
    // Also exercise mutating two potentially-aliased objects of the SAME shape.
    c.bias = before;
    acc += (after - before) + c.impulse + rA.x + rB.y;
  }
  return acc;
}

function sameShapeAliasTest(a, b, k) {
  let sum = 0;
  for (let i = 0; i < k; i++) {
    const vx0 = a.x;
    b.x = vx0 + 3;
    // When a === b, a.x MUST reflect the write to b.x.
    sum += a.x + b.y;
    a.y = b.y + 1;
    sum += b.y;
  }
  return sum;
}

// 2. Shape transitions mid-block and inside loops
function shapeTransitionTest() {
  class Item {
    constructor(v) {
      this.x = v;
      this.y = v * 2;
    }
  }
  let total = 0;
  for (let i = 0; i < 400; i++) {
    const o1 = new Item(i);
    const o2 = new Item(i + 1);
    const alias = (i & 3) === 0 ? o1 : o2;
    o1.x = i + 10;
    // Shape transition on o1 changes its shape; dead-store/load-fwd must respect it.
    if ((i & 7) === 0) {
      o1.extra = i * 3;
    }
    alias.x = alias.x + 5;
    total += o1.x + (o1.extra || 0) + alias.x;
  }
  return total;
}

// 3. Array vs TypedArray element disambiguation
function arrayVsTypedArrayLoop(arr, f64, n) {
  let sum = 0;
  for (let i = 0; i < n; i++) {
    const a0 = arr[0];
    f64[i & 7] = a0 * 1.5 + i;
    // Writing f64 (TypedArray) cannot overwrite arr[0] (plain Array).
    const a0Again = arr[0];
    sum += a0 + a0Again + f64[i & 7];
  }
  return sum;
}

// 4. Dead-store elimination across distinct-shape reads & throw guards
function deadStoreShapeSuite(p, q, triggerThrow) {
  // Dead store to p.x overwritten by p.x before any same-shape read;
  // reading q.x (distinct shape) must not prevent elimination, while
  // throwing/guarding calls must preserve observable writes.
  p.x = 111;
  const qv = q.x;
  p.x = qv + 22;
  if (triggerThrow) {
    throw new Error('guard:' + p.x);
  }
  return p.x + qv;
}

// 5. Short-lived AST-like tree allocation bursts exercising young-gen & survivor config
function astBurstSuite() {
  let checksum = 0;
  const retained = [];
  for (let round = 0; round < 60; round++) {
    let nodes = [];
    for (let i = 0; i < 120; i++) {
      const leafL = { type: 'Literal', value: i, start: i, end: i + 1 };
      const leafR = { type: 'Identifier', name: 'v', start: i + 2, end: i + 3 };
      const bin = { type: 'BinaryExpression', op: '+', left: leafL, right: leafR };
      nodes.push(bin);
    }
    // Retain a tiny fraction across rounds, let >95% die young
    retained.push(nodes[round % nodes.length].left.value);
    if (retained.length > 16) retained.shift();
    for (let j = 0; j < nodes.length; j += 15) {
      checksum = (checksum + nodes[j].left.value + nodes[j].right.end) | 0;
    }
  }
  let rSum = 0;
  for (let i = 0; i < retained.length; i++) rSum += retained[i];
  return checksum + rSum;
}

class VectorShape {
  constructor(x, y) { this.x = x; this.y = y; }
}
class ContactShape {
  constructor(rA, rB, impulse, bias) {
    this.rA = rA;
    this.rB = rB;
    this.impulse = impulse;
    this.bias = bias;
  }
}
class BodyShape {
  constructor(vx, vy) { this.vx = vx; this.vy = vy; this.x = vx + 100; }
}

const contacts = [
  new ContactShape(new VectorShape(1.5, 2.5), new VectorShape(-0.5, 3.5), 0.25, 0),
  new ContactShape(new VectorShape(2.0, -1.0), new VectorShape(4.0, 0.5), 1.5, 0),
];
const body = new BodyShape(3.25, -1.75);
const rContact = shapeAliasLoop(contacts, body, 500);

const s1 = new VectorShape(1, 2);
const s2 = new VectorShape(4, 5);
const rSameAlias = sameShapeAliasTest(s1, s1, 200);
const rDiffAlias = sameShapeAliasTest(s1, s2, 200);

const rTrans = shapeTransitionTest();

const plainArr = [7.5, 2.5];
const f64Arr = new Float64Array(8);
const rArr = arrayVsTypedArrayLoop(plainArr, f64Arr, 300);

const shapeP = new VectorShape(10, 20);
const shapeQ = new BodyShape(30, 40);
const rDeadOk = deadStoreShapeSuite(shapeP, shapeQ, false);
let rDeadErr = '';
try {
  deadStoreShapeSuite(shapeP, shapeQ, true);
} catch (e) {
  rDeadErr = e.message;
}

const rAst = astBurstSuite();

console.log([
  rContact.toFixed(4),
  rSameAlias,
  rDiffAlias,
  rTrans,
  rArr.toFixed(4),
  rDeadOk,
  rDeadErr,
  rAst,
].join('|'));
