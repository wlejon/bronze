'use strict';

// Wave 39 regression test: optimistic exits in rewriteMathValueCall,
// MethodSlot, and MethodProto (calleesOpen), plus deopt fallback paths.

// 1. Aliased Math intrinsics (value-returning + statement-position + rebind/non-number)
let max = Math.max;
let min = Math.min;
let abs = Math.abs;

function mathValueHot(arr, rebindAt, useObj) {
  let sum = 0;
  for (let i = 0; i < arr.length; i++) {
    const v = arr[i];
    // Statement-position aliased Math call (void result in IL).
    abs(v);
    if (i === rebindAt) {
      max = function (a, b) { return a + b + 1; };
    }
    const a = (useObj && i === rebindAt - 1) ? '42' : v;
    const b = (useObj && i === rebindAt - 1) ? { valueOf() { return 7; } } : (i & 7);
    sum += max(a, b) - min(v, 3) + abs(v - 5);
  }
  return sum;
}

const nums = [];
for (let i = 0; i < 400; i++) nums.push((i % 19) - 9);
const mathR1 = mathValueHot(nums, -1, false);
const mathR2 = mathValueHot(nums, 250, true);

// 2. MethodSlot: own data property method on an object, then mutated mid-loop.
function runSlotObj(n, swapAt) {
  let side = 0;
  const obj = {
    k: 2,
    step(x) { return x * this.k + 1; },
    tick(x) { side += (x & 3); },
  };
  let acc = 0;
  for (let i = 0; i < n; i++) {
    if (i === swapAt) {
      obj.step = function (x) { return x * 3 - this.k; };
      obj.tick = function (x) { side += (x & 7) * 2; };
    }
    obj.tick(i);
    acc += obj.step(i & 15);
  }
  return acc * 1000 + side;
}

const slotR1 = runSlotObj(400, -1);
const slotR2 = runSlotObj(400, 220);

// 3. MethodProto with slot-way calleesOpen (static methods on constructor/class).
function Vec3(x, y, z) {
  this.x = x;
  this.y = y;
  this.z = z;
}
Vec3.addToRef = function (a, b, out) {
  out.x = a.x + b.x;
  out.y = a.y + b.y;
  out.z = a.z + b.z;
};
Vec3.dot = function (a, b) {
  return a.x * b.x + a.y * b.y + a.z * b.z;
};

function runStaticMethods(n, swapAt) {
  const a = new Vec3(1, 2, 3);
  const b = new Vec3(4, 5, 6);
  const out = new Vec3(0, 0, 0);
  let sum = 0;
  for (let i = 0; i < n; i++) {
    if (i === swapAt) {
      Vec3.addToRef = function (u, v, o) {
        o.x = u.x - v.x;
        o.y = u.y - v.y;
        o.z = u.z - v.z;
      };
      Vec3.dot = function (u, v) {
        return u.x + v.x + u.y + v.y;
      };
    }
    // Statement-position (void result) + value-returning MethodProto calls.
    Vec3.addToRef(a, b, out);
    sum += Vec3.dot(out, a) + out.x + out.y + out.z;
    a.x = (a.x + 1) % 13;
  }
  return sum;
}

const protoR1 = runStaticMethods(400, -1);
const protoR2 = runStaticMethods(400, 240);

console.log(mathR1, mathR2, slotR1, slotR2, protoR1, protoR2);
