// Native Atomics.* speculation & MIR atomic lowering oracle test:
// exercises all 9 seq_cst ops on Int32Array & Uint32Array (SharedArrayBuffer
// and ArrayBuffer), 1-kind & 2-kind dispatch, tight loops, and exact ECMA-262
// edge-case fallbacks (OOB, negative index, float coercion, Int8/Uint8Array,
// detached ArrayBuffer).

function testInt32Loop(ta, n) {
  Atomics.store(ta, 0, 0);
  Atomics.store(ta, 1, 0x7fffffff);
  Atomics.store(ta, 2, 0);
  Atomics.store(ta, 3, -1);
  let oldSum = 0;
  for (let i = 0; i < n; i++) {
    oldSum = (oldSum + Atomics.add(ta, 0, 3)) | 0;
    Atomics.sub(ta, 0, 1);
    Atomics.or(ta, 2, i & 255);
    Atomics.and(ta, 3, ~(1 << (i & 3)));
    Atomics.xor(ta, 2, 0x55);
  }
  const wrapOld = Atomics.add(ta, 1, 1);
  const wrapNew = Atomics.load(ta, 1);
  const xchgOld = Atomics.exchange(ta, 0, -42);
  const casHit = Atomics.compareExchange(ta, 0, -42, 99);
  const casMiss = Atomics.compareExchange(ta, 0, -42, 123);
  const final0 = Atomics.load(ta, 0);
  const stRet = Atomics.store(ta, 0, -7);
  return [oldSum, wrapOld, wrapNew, xchgOld, casHit, casMiss, final0, stRet, Atomics.load(ta, 0), Atomics.load(ta, 2), Atomics.load(ta, 3)];
}

function testUint32Loop(ta, n) {
  const s1 = Atomics.store(ta, 0, -1);
  const l1 = Atomics.load(ta, 0);
  const a1 = Atomics.add(ta, 0, 1);
  const l2 = Atomics.load(ta, 0);
  Atomics.store(ta, 1, 0);
  for (let i = 0; i < n; i++) {
    Atomics.add(ta, 1, 7);
    Atomics.sub(ta, 1, 2);
  }
  const xchgOld = Atomics.exchange(ta, 0, -2);
  const xchgCur = Atomics.load(ta, 0);
  const casHit = Atomics.compareExchange(ta, 0, -2, 0x70000001);
  const casMiss = Atomics.compareExchange(ta, 0, 12345, 99);
  const orOld = Atomics.or(ta, 0, -0x80000000);
  const andOld = Atomics.and(ta, 0, 0x0fffffff);
  const xorOld = Atomics.xor(ta, 0, -1);
  return [s1, l1, a1, l2, Atomics.load(ta, 1), xchgOld, xchgCur, casHit, casMiss, orOld, andOld, xorOld, Atomics.load(ta, 0)];
}

function polyAtomic(ta, idx, v) {
  const a = Atomics.add(ta, idx, v);
  const b = Atomics.load(ta, idx);
  const c = Atomics.compareExchange(ta, idx, b, b + 1);
  const d = Atomics.store(ta, idx, -1);
  return [a, b, c, d, Atomics.load(ta, idx)];
}

function casSpinLoop(ta, n) {
  Atomics.store(ta, 0, 0);
  Atomics.store(ta, 1, 0);
  for (let i = 0; i < n; i++) {
    while (Atomics.compareExchange(ta, 0, 0, 1) !== 0) {}
    ta[1] = (ta[1] + 1) | 0;
    Atomics.store(ta, 0, 0);
  }
  return Atomics.load(ta, 1);
}

// 1. SharedArrayBuffer Int32Array & Uint32Array hot loops
const sab = new SharedArrayBuffer(64);
const si32 = new Int32Array(sab);
const su32 = new Uint32Array(sab);
console.log("sab-i32:", testInt32Loop(si32, 500).join(","));
console.log("sab-u32:", testUint32Loop(su32, 500).join(","));
console.log("cas-spin:", casSpinLoop(si32, 300));

// 2. Plain ArrayBuffer Int32Array & Uint32Array
const ab = new ArrayBuffer(64);
const ai32 = new Int32Array(ab);
const au32 = new Uint32Array(ab);
console.log("ab-i32:", testInt32Loop(ai32, 200).join(","));
console.log("ab-u32:", testUint32Loop(au32, 200).join(","));

// 3. Polymorphic 2-kind dispatch + fallback to Uint8Array
const pI32 = new Int32Array(4);
const pU32 = new Uint32Array(4);
const pU8 = new Uint8Array(4);
for (let r = 0; r < 80; r++) {
  pI32[0] = 10;
  pU32[0] = 10;
  pU8[0] = 10;
  if (r === 79) {
    console.log("poly-i32:", polyAtomic(pI32, 0, 5).join(","));
    console.log("poly-u32:", polyAtomic(pU32, 0, 5).join(","));
    console.log("poly-u8:", polyAtomic(pU8, 0, 5).join(","));
  } else {
    polyAtomic(pI32, 0, 5);
    polyAtomic(pU32, 0, 5);
  }
}

// 4. Edge-case fallbacks inside hot-compiled function
function edgeCall(fn) {
  try {
    return "ok:" + fn();
  } catch (e) {
    return "err:" + e.name;
  }
}
function addAt(ta, idx, v) {
  return Atomics.add(ta, idx, v);
}
function storeAt(ta, idx, v) {
  return Atomics.store(ta, idx, v);
}
const eArr = new Int32Array(4);
for (let i = 0; i < 100; i++) {
  addAt(eArr, 0, 1);
  storeAt(eArr, 1, i);
}
console.log("oob:", edgeCall(() => addAt(eArr, 4, 1)));
console.log("neg:", edgeCall(() => addAt(eArr, -1, 1)));
console.log("not-ta:", edgeCall(() => addAt([1, 2], 0, 1)));
console.log("float-add:", addAt(eArr, 2, 1.9), Atomics.load(eArr, 2));
console.log("float-store:", storeAt(eArr, 2, -2.9), Atomics.load(eArr, 2));
console.log("neg-zero-store:", Object.is(storeAt(eArr, 2, -0), 0), Atomics.load(eArr, 2));

// 5. Detached ArrayBuffer fallback
const detAb = new ArrayBuffer(16);
const detI32 = new Int32Array(detAb);
for (let i = 0; i < 100; i++) addAt(detI32, 0, 1);
detAb.transfer();
console.log("detached-add:", edgeCall(() => addAt(detI32, 0, 1)));
console.log("detached-load:", edgeCall(() => Atomics.load(detI32, 0)));
