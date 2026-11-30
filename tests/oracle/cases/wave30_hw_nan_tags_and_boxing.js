'use strict';

// 1. Hardware negative NaNs (0/0, Inf-Inf, Math.sqrt(-1), -NaN, -Inf*0)
// stored into double slots, boxed slots, NUMBERS arrays, mixed arrays,
// Map/Set keys, Object.is, Array.prototype.includes, ===, ==, typeof, Truthy.
function hwNanBoxedSuite() {
  const nan0 = 0 / 0;
  const nan1 = Infinity - Infinity;
  const nan2 = Math.sqrt(-1);
  const nan3 = -nan0;
  const nan4 = -(Infinity * 0);
  const nans = [nan0, nan1, nan2, nan3, nan4];

  class Vec2 {
    constructor(x, y) { this.x = x; this.y = y; this.meta = null; }
  }

  const pts = [];
  for (let i = 0; i < nans.length; i++) {
    const p = new Vec2(i * 1.5, nans[i]);
    p.x = p.x - nan3;
    p.meta = nans[(i + 1) % nans.length];
    pts.push(p);
  }

  const numArr = [1.5, 2.5];
  numArr.push(nan3);
  numArr.push(nan4);
  const mixArr = [nan3, 'ok', null, undefined, true, false];

  const m = new Map();
  m.set(nan0, 'found-nan');
  m.set(0, 'zero');
  const s = new Set([nan3, nan4]);

  let out = [];
  for (let i = 0; i < pts.length; i++) {
    const p = pts[i];
    out.push(typeof p.x, typeof p.meta, p.x === p.x ? 1 : 0, p.meta == p.meta ? 1 : 0);
    out.push(Object.is(p.x, NaN) ? 1 : 0, p.x ? 1 : 0, (p.x | 0), String(p.meta));
  }
  out.push(
    typeof numArr[2],
    numArr.includes(nan0) ? 1 : 0,
    numArr.includes(NaN) ? 1 : 0,
    mixArr.includes(nan4) ? 1 : 0,
    m.get(nan4),
    m.get(-0),
    s.size,
    s.has(nan0) ? 1 : 0
  );
  return out.join(',');
}

// 2. Adversarial raw NaN bit patterns from Float64Array / Float32Array / DataView
// hitting 0xFFF9..0xFFFF tag space: MUST canonicalize before reaching Value slots / GC / Map!
function adversarialTypedArrayNaNs() {
  const buf = new ArrayBuffer(32);
  const u32 = new Uint32Array(buf);
  const f64 = new Float64Array(buf);
  const f32 = new Float32Array(buf);
  const dv = new DataView(buf);

  // Little-endian pairs: low 32 bits, high 32 bits
  const patterns = [
    [0x56789ABC, 0xFFF91234], // looks like Tag::Object (0xFFF9)
    [0x00000001, 0xFFFA0000], // looks like Tag::String (0xFFFA)
    [0x00000003, 0xFFFF0000], // looks like undefined (0xFFFF...3)
    [0x00000007, 0xFFFF0000], // looks like hole (0xFFFF...7)
    [0x00000008, 0xFFFF0000], // looks like uninitialized (0xFFFF...8)
  ];

  const box = { v: 1.0 };
  const arr = [0.0];
  const m = new Map();
  let acc = [];

  for (let round = 0; round < patterns.length; round++) {
    u32[0] = patterns[round][0];
    u32[1] = patterns[round][1];
    // Raw Float64Array read + arithmetic through loop
    let v64 = f64[0];
    let loopVal = v64;
    for (let k = 0; k < 3; k++) {
      loopVal = loopVal + 1.0;
    }
    // Raw DataView read
    const vdv = dv.getFloat64(0, true);
    // Adversarial f32 negative NaN -> fpext_f64_f32
    u32[2] = 0xFFFF0000;
    const v32 = f32[2];

    box.v = v64;
    arr[0] = vdv;
    arr.push(v32);
    m.set(loopVal, round);

    // Allocate garbage to exercise GC under stress while boxed values hold canonicalized NaNs
    const junk = { a: v64, b: vdv, c: v32, d: loopVal };
    acc.push(
      typeof v64,
      typeof vdv,
      typeof v32,
      typeof loopVal,
      typeof box.v,
      typeof arr[0],
      Object.is(junk.a, NaN) ? 1 : 0,
      Object.is(junk.c, NaN) ? 1 : 0,
      v64 === v64 ? 1 : 0
    );
  }
  acc.push(m.size, m.get(NaN));
  return acc.join(',');
}

// 3. Immediate tags: bool, null, undefined, holes, TDZ let/const, typeof, == null, ===
function immediateTagSuite() {
  const arr = [1, , 3];
  let sum = 0;
  let undefCount = 0;
  for (let i = 0; i < arr.length; i++) {
    const x = arr[i];
    if (x === undefined) undefCount++;
    if (x == null) sum += 10;
    if (typeof x === 'undefined') sum += 1;
    if (x) sum += 100;
  }

  let tdzErr = 0;
  try {
    (() => {
      const r = tdzVar;
      let tdzVar = 5;
      return r;
    })();
  } catch (e) {
    if (e instanceof ReferenceError) tdzErr = 1;
  }

  const vals = [false, true, null, undefined, 0, -0, '', 'x', {}, Symbol('s'), 10n];
  const row = [];
  for (let i = 0; i < vals.length; i++) {
    const v = vals[i];
    row.push(
      typeof v,
      v ? 1 : 0,
      v == null ? 1 : 0,
      v === undefined ? 1 : 0,
      v === null ? 1 : 0,
      v === true ? 1 : 0,
      v === false ? 1 : 0,
      typeof v === 'boolean' ? 1 : 0,
      typeof v === 'undefined' ? 1 : 0
    );
  }
  return [sum, undefCount, tdzErr, row.join(':')].join('|');
}

// 4. Tight FP Vec2 physics loop exercising raw movsd stores
function fpPhysicsLoop(n) {
  class Body {
    constructor(vx, vy) { this.vx = vx; this.vy = vy; }
  }
  const bA = new Body(1.25, -2.5);
  const bB = new Body(-0.75, 3.5);
  const dv = { x: 0.0, y: 0.0 };
  for (let i = 0; i < n; i++) {
    dv.x = bB.vx - bA.vx + (i & 3) * 0.25;
    dv.y = bB.vy - bA.vy - (i & 3) * 0.125;
    const impX = dv.x * 0.05;
    const impY = dv.y * 0.05;
    bA.vx += impX;
    bA.vy += impY;
    bB.vx -= impX;
    bB.vy -= impY;
  }
  return [bA.vx.toFixed(6), bA.vy.toFixed(6), bB.vx.toFixed(6), bB.vy.toFixed(6)].join(',');
}

console.log([
  hwNanBoxedSuite(),
  adversarialTypedArrayNaNs(),
  immediateTagSuite(),
  fpPhysicsLoop(400),
].join('\n'));
