'use strict';

// Wave 51 regression test:
// 1. Speculated Map.set, Set.add, WeakMap.set, WeakSet.add via Op::CollectionOp
// 2. shape_cells.cpp lazy tombstone compaction & transition traversal
// 3. Large class +2 inline slot headroom

function testMapSet() {
  const m = new Map();
  let sum = 0;
  for (let i = 0; i < 64; i++) {
    const k = 'k' + (i & 31);
    const r = m.set(k, i);
    if (r !== m) return -1;
    m.set(i, i * 2).set('chain_' + i, i + 1);
  }
  const mz = new Map();
  mz.set(-0, 123);
  mz.set('negzero_val', -0);
  mz.set('omitted');
  let negKeyFound = false;
  for (const [k] of mz) {
    if (Object.is(k, 0)) negKeyFound = true;
  }
  const negValPreserved = Object.is(mz.get('negzero_val'), -0);
  const omittedUndef = mz.has('omitted') && mz.get('omitted') === undefined;
  let brandThrew = 0;
  const fake = Object.create(Map.prototype);
  for (let i = 0; i < 35; i++) {
    try {
      (i === 34 ? fake : m).set('probe', i);
    } catch (e) {
      if (e instanceof TypeError) brandThrew++;
    }
  }
  sum += m.size + m.get('k5') + mz.get(0) + (negKeyFound ? 10 : 0) + (negValPreserved ? 20 : 0) +
         (omittedUndef ? 30 : 0) + brandThrew * 40;
  return sum;
}

function testSetAdd() {
  const s = new Set();
  for (let i = 0; i < 64; i++) {
    const r = s.add('v' + (i & 31)).add(i);
    if (r !== s) return -1;
  }
  const sz = new Set();
  sz.add(-0);
  const negZeroNorm = Object.is([...sz][0], 0);
  let brandThrew = 0;
  const fake = Object.create(Set.prototype);
  for (let i = 0; i < 35; i++) {
    try {
      (i === 34 ? fake : s).add('ok');
    } catch (e) {
      if (e instanceof TypeError) brandThrew++;
    }
  }
  return s.size + (s.has(42) ? 5 : 0) + (negZeroNorm ? 15 : 0) + brandThrew * 25;
}

function testWeakSetAndMap() {
  const wm = new WeakMap();
  const ws = new WeakSet();
  const objs = [];
  for (let i = 0; i < 64; i++) {
    const o = { id: i };
    objs.push(o);
    if (wm.set(o, i * 3) !== wm) return -1;
    if (ws.add(o) !== ws) return -1;
  }
  for (let i = 0; i < 64; i++) {
    wm.set(objs[i], wm.get(objs[i]) + 1);
  }
  let primThrew = 0;
  for (let i = 0; i < 40; i++) {
    try {
      wm.set(i === 39 ? 42 : objs[i & 31], i);
    } catch (e) {
      if (e instanceof TypeError) primThrew++;
    }
    try {
      ws.add(i === 39 ? 'bad' : objs[i & 31]);
    } catch (e) {
      if (e instanceof TypeError) primThrew++;
    }
  }
  return wm.get(objs[10]) + (ws.has(objs[63]) ? 7 : 0) + primThrew * 11;
}

class BigPath {
  f0 = 1;
  f1 = 2;
  f2 = 3;
  f3 = 4;
  f4 = 5;
  f5 = 6;
  f6 = 7;
  f7 = 8;
  f8 = 9;
  f9 = 10;
  f10 = 11;
  f11 = 12;
  constructor(a, b, c, d) {
    this.c0 = a;
    this.c1 = b;
    this.c2 = c;
    this.c3 = d;
  }
}

function attachPostCtor(p, opts, tag) {
  p.opts = opts;
  p.tag = tag;
  return p;
}

function testClassHeadroom() {
  let acc = 0;
  for (let i = 0; i < 60; i++) {
    const p = new BigPath(i, i + 1, i + 2, i + 3);
    attachPostCtor(p, i * 2, i & 7);
    p.f0 += 1;
    p.opts += 3;
    acc += p.f0 + p.f11 + p.c3 + p.opts + p.tag;
  }
  return acc;
}

function testShapeWarmingPrefixes() {
  const shapes = [];
  for (let i = 0; i < 24; i++) {
    const o = { p0: 1, p1: 2, p2: 3, p3: 4, p4: 5, p5: 6, p6: 7, p7: 8, p8: 9, p9: 10 };
    o['u_' + i] = i + 1;
    o['v_' + (i & 3)] = i * 2;
    shapes.push(o);
  }
  let total = 0;
  for (let rep = 0; rep < 40; rep++) {
    const o = shapes[rep % shapes.length];
    total += o.p0 + o.p5 + o.p9;
  }
  return total;
}

console.log(testMapSet(), testSetAdd(), testWeakSetAndMap(), testClassHeadroom(), testShapeWarmingPrefixes());
