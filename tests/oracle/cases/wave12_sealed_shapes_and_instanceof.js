"use strict";

class Base {
  constructor(a, b) {
    this.a = a;
    this.b = b;
    Object.seal(this);
  }
}

class Sub extends Base {
  constructor(a, b) {
    super(a, b);
  }
}

class Other {
  constructor(x) {
    this.x = x;
    Object.seal(this);
  }
}

function sumAndMutate(objs) {
  let s = 0;
  let io = 0;
  for (let r = 0; r < 50; r++) {
    for (let i = 0; i < objs.length; i++) {
      const o = objs[i];
      o.a = (o.a + 1) | 0;
      o.b = o.b + 2;
      s = (s + o.a + o.b) | 0;
      if (o instanceof Base) io++;
      if (o instanceof Sub) io += 2;
      if (o instanceof Other) io += 4;
    }
  }
  return s + "|" + io;
}

// Clean sealed Base/Sub array for shape-shared property updates and instanceof checks.
const clean = [];
for (let i = 0; i < 600; i++) {
  clean.push(i & 1 ? new Sub(i, i + 1) : new Base(i, i + 2));
}
const res1 = sumAndMutate(clean);

// Per-instance isolation checks on shared sealed shape.
const s1 = new Base(10, 20);
const s2 = new Base(30, 40);
let errs = [];

errs.push(Object.isSealed(s1), Object.isExtensible(s1));
try { s1.newProp = 1; errs.push("no-throw-add"); } catch (e) { errs.push(e instanceof TypeError); }
try { delete s1.a; errs.push("no-throw-del"); } catch (e) { errs.push(e instanceof TypeError); }

// Lock s1.a non-writable; s2 must remain writable.
Object.defineProperty(s1, "a", { writable: false });
try { s1.a = 99; errs.push("no-throw-nw"); } catch (e) { errs.push(e instanceof TypeError); }
s2.a = 99;
errs.push(s1.a, s2.a);

// Freeze s1; s2 must remain extensible=false, sealed=true, frozen=false, writable=true.
Object.freeze(s1);
try { s1.b = 77; errs.push("no-throw-frz"); } catch (e) { errs.push(e instanceof TypeError); }
s2.b = 77;
errs.push(Object.isFrozen(s1), Object.isFrozen(s2), s1.b, s2.b);

// Other instanceof checks across Base/Sub/Other.
const mix = [new Base(1, 2), new Sub(3, 4), new Other(5), 42, null, "x", [1, 2]];
let ioMix = [];
for (let r = 0; r < 200; r++) {
  let c = 0;
  for (let i = 0; i < mix.length; i++) {
    const v = mix[i];
    if (v instanceof Base) c += 1;
    if (v instanceof Sub) c += 2;
    if (v instanceof Other) c += 4;
    if (v instanceof Array) c += 8;
  }
  if (r === 199) ioMix.push(c);
}

console.log(res1 + "||" + errs.join(",") + "||" + ioMix.join(","));
