// TypedArray.prototype.fill bulk fast path + end-anchored ($) DFA regex + Array.isArray
const u8 = new Uint8Array(12);
u8.fill(0xab, 2, 10);
console.log("u8:", Array.from(u8).join(","));

const u8c = new Uint8ClampedArray(6);
u8c.fill(300, 1, 5);
u8c.fill(-5, 0, 1);
u8c.fill(2.5, 5, 6);
console.log("u8c:", Array.from(u8c).join(","));

const i16 = new Int16Array(6);
i16.fill(-1234, 1, 5);
console.log("i16:", Array.from(i16).join(","));

const u32 = new Uint32Array(8);
u32.fill(0xdeadbeef, 1, 7);
u32.fill(0, 3, 5);
console.log("u32:", Array.from(u32).join(","));

const f32 = new Float32Array(5);
f32.fill(1.5, 1, 4);
console.log("f32:", Array.from(f32).join(","));

const f64 = new Float64Array(5);
f64.fill(-0.25, 0, 4);
console.log("f64:", Array.from(f64).join(","));

const bi = new BigInt64Array(4);
bi.fill(-9007199254740993n, 1, 3);
console.log("bi:", Array.from(bi).map(String).join(","));

// End-anchored & both-anchored DFA regexes with overlapping prefixes (Acorn keyword pattern)
const kw = /^(?:in|instanceof|if|import|for|function|return|const|class|extends|super|default|delete|do|else|export|finally|new|null|switch|this|throw|true|try|typeof|var|void|while|with|break|case|catch|continue|debugger|false)$/;
const words = ["in", "instance", "instanceof", "instanceofX", "if", "iffy", "for", "format", "function", "return", "x", "", "café", "super"];
console.log("kw:", words.map(w => kw.test(w) ? 1 : 0).join(","));

const endOnly = /(?:in|instanceof)$/;
console.log("end:", ["xin", "xinstance", "xinstanceof", "in ", "caféin", ""].map(s => {
  const m = endOnly.exec(s);
  return m ? `${m.index}:${m[0]}` : "null";
}).join(","));

const emptyBoth = /^$/;
console.log("empty:", emptyBoth.test(""), emptyBoth.test("a"));

const endAlone = /$/;
console.log("endAlone:", endAlone.exec("abc").index);

// Array.isArray fast path (primitive, plain, array, Array.prototype, proxy)
const pArr = new Proxy([], {});
const pObj = new Proxy({}, {});
console.log("isArr:", [
  Array.isArray([]),
  Array.isArray({}),
  Array.isArray(42),
  Array.isArray("s"),
  Array.isArray(null),
  Array.isArray(Array.prototype),
  Array.isArray(pArr),
  Array.isArray(pObj),
].map(b => b ? 1 : 0).join(","));
