// Regression test for Wave 134 StaticEvidence (non-PGO AOT + bronze run):
// 1. Branched if/else-if/else constructors (Vec2/Mat22) + Object.create factories
// 2. Return-view propagation (helper returning Uint8Array / { b: Uint16Array })
// 3. Closure-factory object-literal method arg propagation (adler().p(data))
// 4. Optional-param b0 env.set capture (if (!buf) buf = new Uint8Array(...))
// 5. TypedArray.fill() view preservation + S+ PropSlotRead/PropSlotWrite fallback

function Vec2(x, y) {
  if (typeof x === "object" && x !== null) {
    this.x = x.x;
    this.y = x.y;
  } else if (typeof x === "number") {
    this.x = x;
    this.y = y || 0;
  } else {
    this.x = 0;
    this.y = 0;
  }
}
Vec2.prototype.addScaled = function(v, s) {
  this.x += v.x * s;
  this.y += v.y * s;
};

function makePair(a, b) {
  const o = Object.create(null);
  o.first = a;
  o.second = b;
  return o;
}

function makeTable(n) {
  return new Uint16Array(n).fill(3);
}
function makeBundle(n) {
  return { b: new Uint16Array(n), r: n };
}
function makeAdler() {
  let a = 1, b = 0;
  return {
    p(d) {
      for (let i = 0; i < d.length; i++) {
        a = (a + d[i]) % 65521;
        b = (b + a) % 65521;
      }
    },
    d() { return ((b << 16) | a) >>> 0; }
  };
}
function transform(dat, buf) {
  if (!buf) buf = new Uint8Array(dat.length);
  const tbl = makeTable(8);
  const bun = makeBundle(8);
  for (let i = 0; i < 8; i++) bun.b[i] = i * 2;
  for (let i = 0; i < dat.length; i++) {
    buf[i] = (dat[i] + tbl[i & 7] + bun.b[i & 7]) & 255;
  }
  return buf;
}

const p = new Vec2(1, 2);
const q = new Vec2({ x: 3, y: 4 });
const z = new Vec2();
for (let i = 0; i < 1000; i++) {
  p.addScaled(q, 0.25);
  z.addScaled(p, 0.001);
}
const pair = makePair(p.x, z.y);
const src = new Uint8Array(64);
for (let i = 0; i < src.length; i++) src[i] = (i * 17 + 5) & 255;
const out = transform(src);
const ad = makeAdler();
ad.p(out);
// Also trigger S+ fallback with a different shape having `x` at slot 1
const odd = { pad: 9, x: 10, y: 20 };
Vec2.prototype.addScaled.call(odd, q, 2);
console.log(
  "static_nonpgo:",
  Math.round(pair.first),
  Math.round(pair.second),
  ad.d(),
  odd.x,
  odd.y
);
