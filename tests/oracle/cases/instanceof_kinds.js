// instanceof with Array, TypedArray, ArrayBuffer, DataView, Object (7.3.22)
console.log([] instanceof Array);
console.log([] instanceof Object);
console.log({} instanceof Array);
console.log({} instanceof Object);

const f32 = new Float32Array(4);
console.log(f32 instanceof Float32Array);
console.log(f32 instanceof Uint8Array);
console.log(f32 instanceof Array);
console.log(f32 instanceof Object);

const u8 = new Uint8Array(2);
console.log(u8 instanceof Uint8Array);
console.log(u8 instanceof Float32Array);
console.log(u8 instanceof Object);

const buf = new ArrayBuffer(16);
console.log(buf instanceof ArrayBuffer);
console.log(buf instanceof Float32Array);
console.log(buf instanceof Object);

const dv = new DataView(buf);
console.log(dv instanceof DataView);
console.log(dv instanceof ArrayBuffer);
console.log(dv instanceof Object);

const nullProto = Object.create(null);
console.log(nullProto instanceof Object);

// A function's own chain counts, whatever made it.
class Made extends Function {}
const made = new Made("return 1");
function Kind() {}
Kind.prototype = Object.setPrototypeOf({}, Function.prototype);
const given = Object.setPrototypeOf(function () {}, Kind.prototype);
class Base {}
class Derived extends Base {}
console.log("functions", made instanceof Made, given instanceof Kind, given instanceof Function, Derived instanceof Base, Derived instanceof Object);
