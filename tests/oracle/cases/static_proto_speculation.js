// Wave 127: StaticEvidence non-PGO speculation coverage.

// 1. Sloppy-this ES5 constructor with early-exit guard & symmetric if/else diamond
//    plus Object.create factory and leaf prototype method.
var Body = (function() {
  function Body2(dynamic, mass) {
    if (!(this instanceof Body2)) {
      return new Body2(dynamic, mass);
    }
    this.tag = dynamic ? 1 : 0;
    if (dynamic) {
      this.mass = mass;
      this.invMass = 1 / mass;
    } else {
      this.mass = 0;
      this.invMass = 0;
    }
    this.vx = 0;
    this.vy = 0;
  }
  Body2.prototype.isDyn = function() {
    return this.tag === 1;
  };
  Body2.prototype.stepVel = function(dt, gx, gy) {
    if (this.isDyn()) {
      this.vx += dt * gx * this.invMass;
      this.vy += dt * gy * this.invMass;
    }
    return this.vx + this.vy;
  };
  Body2.make = function(x, y) {
    var v = Object.create(Object.prototype);
    v.x = x;
    v.y = y;
    return v;
  };
  function stepLoop(bodies, n) {
    var acc = 0;
    for (var i = 0; i < n; ++i) {
      var b = bodies[i % bodies.length];
      acc += b.stepVel(0.5, 2, -4);
      var tmp = new Body2(true, 2);
      acc += tmp.invMass;
    }
    return acc;
  }
  return { Body2: Body2, stepLoop: stepLoop };
})();

var bodies = new Array(3);
bodies[0] = new Body.Body2(true, 2);
bodies[1] = Body.Body2(false, 5);
bodies[2] = new Body.Body2(true, 4);
var v1 = Body.Body2.make(3, 4);
var v2 = { x: 5, y: 6 };
console.log("body=" + Body.stepLoop(bodies, 6) + " vec=" + (v1.x + v2.y));

// 2. Property-to-property TypedArray copy + optional Uint8Array param + string param.
function State() {
  this.lendyn = null;
  this.lencode = null;
  this.input = null;
}
function initState(st, data) {
  st.lendyn = new Int32Array(16);
  for (var i = 0; i < 16; ++i) st.lendyn[i] = i * 3 + 1;
  st.lencode = st.lendyn;
  if (data instanceof ArrayBuffer) st.input = new Uint8Array(data);
  else st.input = data;
}
function sumCodes(st, optBuf) {
  var buf = optBuf;
  if (!buf) buf = new Uint8Array(16);
  var lcode = st.lencode;
  var inp = st.input;
  var s = 0;
  for (var i = 0; i < 16; ++i) {
    buf[i] = (lcode[i] + inp[i]) & 255;
    s += buf[i];
  }
  return s;
}
function loadMaybeString(data) {
  if (data instanceof ArrayBuffer) data = new Uint8Array(data);
  var s = 0;
  for (var i = 0; i < data.length; ++i) {
    s += typeof data === "string" ? data.charCodeAt(i) : data[i];
  }
  return s;
}
var st = new State();
var raw = new Uint8Array(16);
for (var i = 0; i < 16; ++i) raw[i] = i + 10;
initState(st, raw);
console.log("codes=" + sumCodes(st, undefined) + " str=" + loadMaybeString("ABCD") + " ta=" + loadMaybeString(raw.buffer));
