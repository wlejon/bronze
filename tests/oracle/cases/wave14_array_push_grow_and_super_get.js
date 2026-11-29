"use strict";

// Tests direct bare-array push capacity growth (1-arg and multi-arg), non-bare/frozen/sealed
// fallbacks, plus cached `super.prop`, multi-level inherited `super.method`, `super.getter`
// `this`-binding, and prototype mutation invalidation.

function testPush() {
  let total = 0;
  for (let r = 0; r < 60; r++) {
    const a = [];
    for (let i = 0; i < 20; i++) a.push(i + r);
    for (let i = 0; i < 5; i++) a.push(i, i + 1, "x" + (i & 3));
    total = (total + a.length + a[19] + a[21]) | 0;
  }
  const fz = Object.freeze([1, 2]);
  let err = false;
  try { fz.push(3); } catch (e) { err = e instanceof TypeError; }
  const custom = [1, 2];
  custom.push = function (v) { return this.length + v + 100; };
  return total + "|" + err + "|" + custom.push(5);
}

class Grand {
  base() { return 10; }
}
Grand.prototype.gval = 100;

class Base extends Grand {
  constructor(v) {
    super();
    this.v = v;
  }
  compute(k) { return this.v * 2 + k; }
  get acc() { return this.v + 77; }
}
Base.prototype.pval = 33;

class Child extends Base {
  run(k) {
    return super.compute(k) + super.base() + super.pval + super.gval + super.acc;
  }
}

function testSuper() {
  const kids = [new Child(1), new Child(2), new Child(3)];
  let sum = 0;
  for (let r = 0; r < 60; r++) {
    for (let i = 0; i < kids.length; i++) sum += kids[i].run(r);
  }
  Base.prototype.pval = 44;
  Grand.prototype.gval = 200;
  sum += kids[0].run(1);
  // Dynamically shadow data slot on Grand.prototype via delete+add on Base.prototype.
  Base.prototype.gval = 300;
  sum += kids[1].run(2);
  return sum;
}

console.log(testPush() + "|" + testSuper());
