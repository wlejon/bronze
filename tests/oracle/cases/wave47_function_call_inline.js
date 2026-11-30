'use strict';

// Wave 47 regression test: inline Function.prototype.call lowering via
// Op::IsPlainFunction -> Op::DynamicCall, covering PGO devirtualization,
// polymorphic callees, strict/sloppy `this`, builtins, async/generators,
// own-property shadowing, prototype overrides, static call inheritance,
// class constructors, non-function objects, and Proxies.

function addStrict(a, b) {
  return (this ? this.base : 0) + a + b;
}

function makeClosure(k) {
  return function (x) {
    return this.scale * (x + k);
  };
}

function zeroArgStrict() {
  return this === undefined ? 42 : -1;
}

function zeroArgSloppy() {
  return (function () { return this === globalThis ? 1 : 0; }).call(undefined);
}

// 1. Monomorphic & polymorphic loops (PGO harvesting + inline DynamicCall).
let monoSum = 0;
let polySum = 0;
const ctx = { base: 10, scale: 3 };
const polyFns = [makeClosure(1), makeClosure(2), makeClosure(5)];
for (let i = 0; i < 160; i++) {
  monoSum += addStrict.call(ctx, i, 2);
  monoSum += zeroArgStrict.call();
  const fn = polyFns[i % polyFns.length];
  polySum += fn.call(ctx, i);
  // Unused result path
  fn.call(ctx, i);
}

// 2. Native/builtin and bound functions.
const sliceRes = Array.prototype.slice.call([10, 20, 30, 40], 1, 3).join(':');
const ownObj = { a: 1 };
const hasOwnRes = Object.prototype.hasOwnProperty.call(ownObj, 'a') + ',' +
                  Object.prototype.hasOwnProperty.call(ownObj, 'b');
const bound = addStrict.bind({ base: 100 }, 5);
const boundRes = bound.call({ base: 999 }, 7);

// 3. Generator and async functions.
function* genFn(x) {
  yield this.v + x;
  yield this.v + x + 1;
}
const g = genFn.call({ v: 50 }, 4);
const genRes = g.next().value + ',' + g.next().value;

// 4. Own-property shadowing `call`, setPrototypeOf({ call }), and setPrototypeOf(null).
function shadowTarget(x) { return x; }
shadowTarget.call = function (self, x) { return 900 + x; };
function protoTarget(x) { return x; }
Object.setPrototypeOf(protoTarget, { call(self, x) { return 800 + x; } });
function nullProtoTarget(x) { return x; }
Object.setPrototypeOf(nullProtoTarget, null);
let nullProtoThrew = false;
try {
  nullProtoTarget.call({}, 1);
} catch (e) {
  nullProtoThrew = e instanceof TypeError;
}

// 5. Static `call` inherited through `class Sub extends Base`.
class BaseWithCall {
  static call(x) { return 700 + x; }
}
class SubWithCall extends BaseWithCall {}
class PlainCtor {
  constructor(x) { this.x = x; }
}
let ctorThrew = false;
try {
  PlainCtor.call({}, 1);
} catch (e) {
  ctorThrew = e instanceof TypeError;
}

// 6. Plain object with `.call` and callable Proxy over a function.
const customObj = { factor: 4, call(x) { return this.factor * x; } };
function proxyBase(x) { return this.offset + x; }
const proxyCallable = new Proxy(proxyBase, {
  apply(target, thisArg, argList) {
    return 1000 + target.apply(thisArg, argList);
  }
});

// 7. Many arguments (17 args total -> 18 operands on DynamicCall, or spread fallback).
function sum16(a1,a2,a3,a4,a5,a6,a7,a8,a9,a10,a11,a12,a13,a14,a15,a16) {
  return this.b + a1+a2+a3+a4+a5+a6+a7+a8+a9+a10+a11+a12+a13+a14+a15+a16;
}
const manyRes = sum16.call({ b: 10 }, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16);

print(monoSum, polySum, zeroArgSloppy(), sliceRes, hasOwnRes, boundRes, genRes);
print(shadowTarget.call(null, 5), protoTarget.call(null, 6), nullProtoThrew,
      SubWithCall.call(7), ctorThrew, customObj.call(8),
      proxyCallable.call({ offset: 20 }, 9), manyRes);
