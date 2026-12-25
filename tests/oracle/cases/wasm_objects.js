// WebAssembly.Memory, Table, Global, Tag and Exception made from JS.

function attempt(label, fn) {
  try {
    fn();
    console.log(label, "no error");
  } catch (e) {
    console.log(label, e.name);
  }
}

// An exported function to put in tables: () -> i32, 42.
const seven = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array([
  0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
  1, 5, 1, 0x60, 0, 1, 0x7f,
  3, 2, 1, 0,
  7, 5, 1, 1, 0x66, 0, 0,
  10, 6, 1, 4, 0, 0x41, 42, 0x0b,
]))).exports.f;
console.log(seven());

// ---- Memory

{
  const m = new WebAssembly.Memory({ initial: 1, maximum: 3 });
  const b = m.buffer;
  console.log(b instanceof ArrayBuffer, b.byteLength, b === m.buffer);
  new Uint8Array(b)[5] = 77;
  console.log(m.grow(1), b.byteLength, m.buffer === b, m.buffer.byteLength, new Uint8Array(m.buffer)[5]);
  attempt("grow past maximum", () => m.grow(5));
  attempt("transfer", () => m.buffer.transfer());
  attempt("transfer list", () => structuredClone(1, { transfer: [m.buffer] }));
  console.log(m.buffer.byteLength);
}
attempt("Memory()", () => new WebAssembly.Memory());
attempt("Memory({})", () => new WebAssembly.Memory({}));
attempt("initial -1", () => new WebAssembly.Memory({ initial: -1 }));
attempt("initial NaN", () => new WebAssembly.Memory({ initial: NaN }));
attempt("max < initial", () => new WebAssembly.Memory({ initial: 3, maximum: 1 }));
attempt("too many pages", () => new WebAssembly.Memory({ initial: 65537 }));
attempt("shared without maximum", () => new WebAssembly.Memory({ initial: 1, shared: true }));
attempt("grow receiver", () => WebAssembly.Memory.prototype.grow.call({}, 1));
{
  const s = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const b = s.buffer;
  console.log(b instanceof SharedArrayBuffer, s.grow(1), b.byteLength, s.buffer.byteLength, s.buffer === b);
}
{
  const big = new WebAssembly.Memory({ initial: 1n, maximum: 4n, address: "i64" });
  console.log(big.grow(2n) === 1n, big.buffer.byteLength);
  attempt("i64 grow(1)", () => big.grow(1));
  attempt("i64 initial 1", () => new WebAssembly.Memory({ initial: 1, address: "i64" }));
  attempt("address i16", () => new WebAssembly.Memory({ initial: 1, address: "i16" }));
}
{
  const r = new WebAssembly.Memory({ initial: 1, maximum: 3 });
  const before = r.buffer;
  const b = r.toResizableBuffer();
  console.log(before.byteLength, b.resizable, b.byteLength, b.maxByteLength, r.buffer === b,
    r.toResizableBuffer() === b);
  const view = new Uint8Array(b);
  r.grow(1);
  console.log(b.byteLength, view.length, r.buffer === b);
  b.resize(196608);
  console.log(b.byteLength, view.length, r.buffer.byteLength);
  attempt("shrink", () => b.resize(65536));
  attempt("part of a page", () => b.resize(196609));
  attempt("transfer resizable", () => b.transfer());
  const fixed = r.toFixedLengthBuffer();
  console.log(fixed.resizable, fixed.byteLength, b.byteLength, r.buffer === fixed, r.toFixedLengthBuffer() === fixed);
  attempt("no maximum", () => new WebAssembly.Memory({ initial: 1 }).toResizableBuffer());
}

// ---- Table

{
  const t = new WebAssembly.Table({ element: "anyfunc", initial: 2, maximum: 4 });
  console.log(t.length, t.get(0));
  t.set(0, seven);
  console.log(t.get(0) === seven, t.get(0)());
  attempt("set a JS function", () => t.set(1, () => 1));
  attempt("get(2)", () => t.get(2));
  attempt("set(2)", () => t.set(2, null));
  t.set(0);
  console.log(t.get(0), t.grow(1, seven), t.length, t.get(2) === seven);
  attempt("grow past maximum", () => t.grow(2));
}
{
  const o = {};
  const t = new WebAssembly.Table({ element: "externref", initial: 2 }, o);
  console.log(t.get(1) === o);
  t.set(0);
  t.set(1, null);
  console.log(t.get(0), t.get(1));
}
{
  const t = new WebAssembly.Table({ element: "externref", initial: 1n, address: "i64" }, "x");
  console.log(t.length === 1n, t.get(0n), t.grow(1n, "y") === 1n, t.get(1n));
}
attempt("Table i32", () => new WebAssembly.Table({ element: "i32", initial: 1 }));
attempt("Table no element", () => new WebAssembly.Table({ initial: 1 }));
attempt("Table no initial", () => new WebAssembly.Table({ element: "anyfunc" }));
attempt("Table max < initial", () => new WebAssembly.Table({ element: "anyfunc", initial: 2, maximum: 1 }));
attempt("Table too large", () => new WebAssembly.Table({ element: "anyfunc", initial: 10000001 }));

// ---- Global

{
  const g = new WebAssembly.Global({ value: "i32", mutable: true }, 5);
  g.value = 2 ** 32 + 7;
  console.log(g.value, g.valueOf());
  g.value = -(2 ** 31) - 1;
  console.log(g.value);
  g.value = { valueOf: () => "0x10" };
  console.log(g.value);
  attempt("i32 = 1n", () => { g.value = 1n; });
  attempt("i32 = symbol", () => { g.value = Symbol(); });
}
{
  const g = new WebAssembly.Global({ value: "i64", mutable: true }, 2n ** 64n - 1n);
  console.log(g.value === -1n);
  g.value = -(2n ** 63n) - 1n;
  console.log(g.value === 2n ** 63n - 1n);
  attempt("i64 = 1", () => { g.value = 1; });
}
console.log(new WebAssembly.Global({ value: "f32" }, 0.1).value === Math.fround(0.1),
  new WebAssembly.Global({ value: "f64" }, 0.1).value, new WebAssembly.Global({ value: "f64" }).value,
  new WebAssembly.Global({ value: "i64" }).value === 0n);
console.log(new WebAssembly.Global({ value: "externref" }).value,
  new WebAssembly.Global({ value: "externref" }, null).value, new WebAssembly.Global({ value: "anyfunc" }).value,
  new WebAssembly.Global({ value: "anyfunc" }, seven).value === seven);
attempt("immutable", () => { new WebAssembly.Global({ value: "i32" }, 5).value = 6; });
attempt("v128", () => new WebAssembly.Global({ value: "v128" }));
attempt("unknown type", () => new WebAssembly.Global({ value: "i8" }));

// ---- Tag and Exception

{
  const tag = new WebAssembly.Tag({ parameters: ["i32", "externref"] });
  const other = new WebAssembly.Tag({ parameters: ["i32", "externref"] });
  const o = {};
  const e = new WebAssembly.Exception(tag, [42.9, o]);
  console.log(e instanceof WebAssembly.Exception, e instanceof Error, Object.prototype.toString.call(e));
  console.log(e.is(tag), e.is(other), e.getArg(tag, 0), e.getArg(tag, 1) === o, e.stack);
  attempt("getArg(tag, 2)", () => e.getArg(tag, 2));
  attempt("getArg(other, 0)", () => e.getArg(other, 0));
  attempt("too few", () => new WebAssembly.Exception(tag, [1]));
  attempt("not a tag", () => new WebAssembly.Exception({}, []));
  attempt("JSTag", () => new WebAssembly.Exception(WebAssembly.JSTag, [1]));
  attempt("is()", () => e.is());
  console.log(typeof new WebAssembly.Exception(tag, [1, 2], { traceStack: true }).stack);
  class Mine extends WebAssembly.Exception {}
  const mine = new Mine(tag, [1, "s"]);
  console.log(mine instanceof Mine, mine.is(tag), mine.getArg(tag, 1));
}
console.log(WebAssembly.JSTag instanceof WebAssembly.Tag, WebAssembly.JSTag === WebAssembly.JSTag);
attempt("Tag()", () => new WebAssembly.Tag());
attempt("Tag type", () => new WebAssembly.Tag({ parameters: ["x"] }));
