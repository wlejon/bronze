'use strict';

function mapFastSuite() {
  const m = new Map();
  const objs = [];
  for (let i = 0; i < 40; i++) objs.push({ id: i, nested: [i, i + 1] });

  // String & number inserts across capacities 8 -> 16 -> 32 -> 64 -> 128
  for (let i = 0; i < 70; i++) {
    m.set('k' + i, i * 2);
    m.set(i, 'n' + i);
  }
  // Updates in place
  for (let i = 0; i < 70; i += 2) {
    m.set('k' + i, i * 3);
    m.set(i, 'u' + i);
  }
  // -0 / +0 / NaN SameValueZero key semantics
  m.set(-0, 'zero');
  m.set(+0, 'zero2');
  m.set(0 / 0, 'nan1');
  m.set(Number('x'), 'nan2');

  // Object keys + GC churn via allocations
  for (let i = 0; i < objs.length; i++) {
    m.set(objs[i], { sum: i + 10 });
  }
  for (let i = 0; i < 200; i++) {
    const tmp = { garbage: [i, i + 1, i + 2] };
    if (i % 5 === 0) m.delete('k' + (i % 70));
    m.set('k' + (i % 70), i + tmp.garbage[0]);
  }
  // Update object keys after GC churn (may have invalidated epoch)
  for (let i = 0; i < objs.length; i++) {
    m.set(objs[i], m.get(objs[i]).sum + 5);
  }

  let acc = [m.size, m.get(0), m.get(-0), m.get(NaN)];
  for (let i = 0; i < 10; i++) acc.push(m.get('k' + i), m.get(i), m.get(objs[i]));
  return acc.join('|');
}

function setFastSuite() {
  const s = new Set();
  const a = { k: 'a' };
  const b = { k: 'b' };
  for (let i = 0; i < 50; i++) s.add('s' + i);
  // Duplicate adds must preserve insertion order
  for (let i = 0; i < 50; i += 3) s.add('s' + i);
  s.delete('s10');
  s.add('s10');
  s.add(a);
  s.add(b);
  s.add(a);
  s.add(-0);
  s.add(+0);
  s.add(NaN);
  s.add(0 / 0);
  const items = [];
  for (const v of s) items.push(typeof v === 'object' ? v.k : String(v));
  return s.size + ':' + items.join(',');
}

function weakFastSuite() {
  const wm = new WeakMap();
  const ws = new WeakSet();
  const keys = [];
  for (let i = 0; i < 80; i++) keys.push({ idx: i });

  for (let i = 0; i < keys.length; i++) {
    wm.set(keys[i], i * 7);
    ws.add(keys[i]);
  }
  // Churn young objects to trigger minor collections between weak sets
  for (let i = 0; i < 300; i++) {
    const ep = { dead: i, arr: [1, 2, 3, 4] };
    wm.set(ep, i);
    ws.add(ep);
  }
  for (let i = 0; i < keys.length; i += 2) {
    wm.set(keys[i], wm.get(keys[i]) + 1);
    ws.add(keys[i]);
  }
  let sum = 0;
  let hits = 0;
  for (let i = 0; i < keys.length; i++) {
    sum += wm.get(keys[i]);
    if (ws.has(keys[i])) hits++;
  }
  return sum + ':' + hits;
}

function applyFastSuite() {
  function sum5(a, b, c, d, e) {
    return (a || 0) + (b || 0) * 2 + (c || 0) * 3 + (d || 0) * 4 + (e || 0) * 5 + this.bias;
  }
  const ctx = { bias: 100 };
  const holey = [1, , 3];
  const r0 = sum5.apply(ctx, []);
  const r2 = sum5.apply(ctx, [1, 2]);
  const r5 = sum5.apply(ctx, [1, 2, 3, 4, 5]);
  const rh = sum5.apply(ctx, holey);

  const arr = [10, 20];
  Array.prototype.push.apply(arr, [30, 40, 50]);
  const mx = Math.max.apply(null, [3, 99, 12, -5, 42]);

  function varSum() {
    let s = 0;
    for (let i = 0; i < arguments.length; i++) s += arguments[i];
    return s;
  }
  const a16 = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16];
  const r16 = varSum.apply(null, a16);
  return [r0, r2, r5, rh, arr.join(','), mx, r16].join('|');
}

console.log(mapFastSuite());
console.log(setFastSuite());
console.log(weakFastSuite());
console.log(applyFastSuite());
