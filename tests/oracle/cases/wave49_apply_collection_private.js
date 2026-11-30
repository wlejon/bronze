'use strict';

// Wave 49 regression test:
// 1. Inline Function.prototype.apply dispatch + __bronze_fn_apply_stub
// 2. Inline __bronze_collection_op_stub (Map/Set/WeakMap/WeakSet get/has)
// 3. Zero-root map_probe fast paths for private fields/methods (#x)

function sumArgs(a, b, c) {
  const x = this && this.base ? this.base : 0;
  return x + (a || 0) + (b || 0) + (c || 0);
}

const restApply = (r, n, ...o) => sumArgs.apply(n, o);

function testApply() {
  let out = 0;
  const ctx = { base: 100 };

  for (let i = 0; i < 60; i++) {
    out += sumArgs.apply();
    out += sumArgs.apply(ctx);
    out += sumArgs.apply(ctx, null);
    out += sumArgs.apply(ctx, undefined);
    out += sumArgs.apply(ctx, []);
    out += sumArgs.apply(ctx, [1, 2, 3], 999);
    out += restApply(1, ctx, i & 7, 2);
    out += Math.max.apply(null, [3, i % 11, 5]);
    const pushed = [1];
    Array.prototype.push.apply(pushed, [7, 8]);
    out += pushed.length + pushed[2];
    const sparse = [10, , 30];
    out += sumArgs.apply(ctx, sparse);
    out += sumArgs.apply(ctx, { length: 2, 0: 4, 1: 5 });
    const many = [1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2];
    out += ((...xs) => xs.length + xs[17]).apply(null, many);
  }

  function throwsInApply(x) {
    if (x < 0) throw new Error('neg:' + x);
    return x * 2;
  }
  try {
    throwsInApply.apply(null, [-3]);
  } catch (e) {
    out += e.message === 'neg:-3' ? 500 : -1;
  }

  const customFn = function (a) { return a + 10; };
  customFn.apply = function (t, arr) { return arr[0] + 77; };
  out += customFn.apply(null, [5]);

  const reProtoFn = function (a) { return a + 1; };
  Object.setPrototypeOf(reProtoFn, { apply: (t, arr) => arr[0] + 333 });
  out += reProtoFn.apply(null, [7]);

  const proxied = new Proxy(sumArgs, {});
  out += proxied.apply(ctx, [2, 3, 4]);

  // Sparse hole falling through Array.prototype index lookup (trip hazard late).
  const lateProto = [11];
  out += sumArgs.apply(ctx, lateProto);

  return out;
}

function testCollections() {
  let out = 0;
  const kObj1 = { id: 1 };
  const kObj2 = { id: 2 };
  const kSym = Symbol('s');
  const m = new Map([
    ['LiteralKey', 11],
    ['Dyn' + 'Key', 22],
    [kObj1, 33],
    [kSym, 44],
    [0, 55],
    [NaN, 66],
    [undefined, 77],
    [null, 88],
    [true, 99],
  ]);
  const s = new Set(['LiteralKey', 'Dyn' + 'Key', kObj1, kSym, 0, NaN]);
  const wm = new WeakMap([[kObj1, 123]]);
  const ws = new WeakSet([kObj1]);

  for (let i = 0; i < 60; i++) {
    const dyn = ['Dyn', 'Key'].join('');
    out += m.get('LiteralKey') + m.get(dyn) + m.get(kObj1) + m.get(kSym);
    out += m.get(-0) + m.get(NaN) + m.get(undefined) + m.get(null) + m.get(true);
    out += (m.get('missing') === undefined ? 1 : 0) + (m.has(kObj2) ? 0 : 2);
    out += (s.has(dyn) ? 3 : 0) + (s.has(kObj2) ? 0 : 4) + (s.has(NaN) ? 5 : 0);
    out += wm.get(kObj1) + (wm.get(kObj2) === undefined ? 6 : 0);
    out += (wm.has(kObj1) ? 7 : 0) + (wm.has('nonObj') ? 0 : 8);
    out += (ws.has(kObj1) ? 9 : 0) + (ws.has(kObj2) ? 0 : 10) + (ws.has(42) ? 0 : 11);
    if (i === 30) {
      // Trigger young GC while collection index uses movable kObj1.
      let tmp = null;
      for (let g = 0; g < 200; g++) tmp = { idx: g, next: tmp };
      out += tmp ? 1 : 0;
    }
  }

  // Brand mismatch checks.
  try {
    const fakeMap = Object.create(Map.prototype);
    Map.prototype.get.call(fakeMap, 'LiteralKey');
    out -= 1000;
  } catch (e) {
    out += 13;
  }
  try {
    const fakeSetAsMap = Reflect.construct(Set, [], Map);
    Map.prototype.get.call(fakeSetAsMap, 'x');
    out -= 1000;
  } catch (e) {
    out += 17;
  }
  return out;
}

class Holder {
  #val;
  constructor(v) { this.#val = v; }
  bump(d) {
    this.#val += d;
    return #val in this ? this.#val : -1;
  }
  static readOther(o) { return o.#val; }
}

function testPrivate() {
  let out = 0;
  const h = new Holder(10);
  for (let i = 0; i < 80; i++) {
    out += h.bump(i & 3);
  }
  try {
    Holder.readOther({});
    out -= 1000;
  } catch (e) {
    out += 29;
  }
  return out;
}

console.log(testApply(), testCollections(), testPrivate());
