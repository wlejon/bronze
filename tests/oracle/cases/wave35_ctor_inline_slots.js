'use strict';

// 1. ES5 function declaration constructor with > 20 numeric & object fields.
function Body(id, x, y, vx, vy, m, r, tag) {
  this.id = id;
  this.f01 = x;
  this.f02 = y;
  this.f03 = vx;
  this.f04 = vy;
  this.f05 = m;
  this.f06 = r;
  this.f07 = x + y;
  this.f08 = vx - vy;
  this.f09 = m * r;
  this.f10 = 0.5;
  this.f11 = 1.25;
  this.f12 = -2.5;
  this.f13 = id * 3;
  this.f14 = id + 100;
  this.f15 = 0;
  this.f16 = 1;
  this.f17 = tag;
  this.f18 = { a: id, b: x };
  this.f19 = [x, y];
  if (id % 2 === 0) this.f20 = 'even';
  else this.f20 = 'odd';
  this.f21 = true;
}

Body.prototype.step = function (dt) {
  this.f01 += this.f03 * dt;
  this.f02 += this.f04 * dt;
  this.f15 = this.f01 * this.f05 + this.f02 * this.f06;
  return this.f15;
};

// 2. ES5 function expression constructor.
const Thing = function (seed) {
  this.t0 = seed;
  this.t1 = seed + 1;
  this.t2 = seed + 2;
  this.t3 = seed + 3;
  this.t4 = seed + 4;
  this.t5 = seed + 5;
  this.t6 = seed + 6;
  this.t7 = seed + 7;
  this.t8 = seed + 8;
  this.t9 = seed + 9;
  this.t10 = 's' + seed;
  this.t11 = { seed };
};

// 3. Anonymous class expression + late field + anonymous subclass + subclass of ES5 ctor.
const AnonBase = class {
  b0 = 10;
  b1 = 20;
  constructor(v) {
    this.a0 = v;
    this.a1 = v * 2;
    this.a2 = v * 3;
    this.a3 = v * 4;
    this.a4 = v * 5;
    this.a5 = v * 6;
    this.a6 = v * 7;
    this.a7 = v * 8;
  }
  initLate(k) {
    this.late0 = k;
    this.late1 = k + 1;
  }
};

const AnonSub = class extends AnonBase {
  constructor(v, s) {
    super(v);
    this.s0 = s;
    this.s1 = s + 1;
    this.s2 = s + 2;
    this.s3 = s + 3;
    this.s4 = s + 4;
    this.s5 = s + 5;
  }
};

const SubOfEs5 = class extends Body {
  constructor(id, x, y, extra) {
    super(id, x, y, 1.5, -0.5, 2.0, 0.25, 'sub');
    this.ex0 = extra;
    this.ex1 = extra * 2;
    this.ex2 = extra * 3;
    this.ex3 = extra * 4;
  }
};

// 4. Prototype replacement after constructor definition.
function ProtoSwap(n) {
  for (let i = 0; i < 1; i++) {
    this.p0 = n;
    this.p1 = n + 1;
    this.p2 = n + 2;
    this.p3 = n + 3;
    this.p4 = n + 4;
    this.p5 = n + 5;
    this.p6 = n + 6;
    this.p7 = n + 7;
  }
}
ProtoSwap.prototype = {
  total() {
    return this.p0 + this.p1 + this.p2 + this.p3 + this.p4 + this.p5 + this.p6 + this.p7;
  },
};

const bodies = [];
for (let i = 0; i < 200; i++) {
  const b = new Body(i, i * 0.5, -i * 0.25, 0.1, 0.2, 2.0, 1.5, 'b' + i);
  if (i % 7 === 0) delete b.f21;
  b.step(0.5);
  bodies.push(b);
}
const bKeys = Object.keys(bodies[1]);
const bDelKeys = Object.keys(bodies[0]);

const th = new Thing(42);
const asub = new AnonSub(3, 100);
asub.initLate(99);
const ses5 = new SubOfEs5(5, 1.0, 2.0, 11);
ses5.step(0.5);
const ps = new ProtoSwap(10);

console.log(
  bodies[199].step(0.25).toFixed(4),
  bKeys.length,
  bDelKeys.length,
  th.t0 + th.t9 + th.t10,
  asub.a0 + asub.a7 + asub.b1 + asub.s5 + asub.late1,
  ses5.f15.toFixed(4),
  ses5.ex3,
  ps.total()
);
