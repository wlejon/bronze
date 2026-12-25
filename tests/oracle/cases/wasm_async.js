// WebAssembly.compile, instantiate and their streaming forms, and structured
// clone of modules and shared memories.

// (module (import "m" "n" (global i32)) (func (export "f") (result i32) global.get 0))
const bytes = new Uint8Array([
  0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
  1, 5, 1, 0x60, 0, 1, 0x7f,
  2, 8, 1, 1, 0x6d, 1, 0x6e, 3, 0x7f, 0,
  3, 2, 1, 0,
  7, 5, 1, 1, 0x66, 0, 0,
  10, 6, 1, 4, 0, 0x23, 0, 0x0b,
]);
const imports = { m: { n: 11 } };

async function attempt(label, promise) {
  try {
    await promise;
    console.log(label, "no error");
  } catch (e) {
    console.log(label, e.name);
  }
}
const respond = (type, status = 200) => new Response(bytes, { status, headers: { "Content-Type": type } });

async function main() {
  const compiling = WebAssembly.compile(bytes);
  console.log(compiling instanceof Promise);
  const module = await compiling;
  console.log(module instanceof WebAssembly.Module, WebAssembly.Module.exports(module).length);

  // The bytes are taken when the call is made.
  const copy = bytes.slice();
  const early = WebAssembly.compile(copy);
  copy.fill(0);
  console.log((await early) instanceof WebAssembly.Module);

  const both = await WebAssembly.instantiate(bytes, imports);
  console.log(Object.keys(both).join(), both.module instanceof WebAssembly.Module, both.instance.exports.f());
  const instance = await WebAssembly.instantiate(module, { m: { n: 12 } });
  console.log(instance instanceof WebAssembly.Instance, instance.exports.f());

  await attempt("compile()", WebAssembly.compile());
  await attempt("compile(garbage)", WebAssembly.compile(new Uint8Array([1, 2, 3])));
  await attempt("instantiate(garbage)", WebAssembly.instantiate(new Uint8Array([1, 2, 3])));
  await attempt("instantiate without imports", WebAssembly.instantiate(bytes));
  await attempt("instantiate(module, {m})", WebAssembly.instantiate(module, { m: {} }));
  await attempt("instantiate(bytes, 5)", WebAssembly.instantiate(bytes, 5));

  const many = await Promise.all(Array.from({ length: 8 }, (_, n) => WebAssembly.instantiate(bytes, { m: { n } })));
  console.log(many.map((r) => r.instance.exports.f()).join());

  // ---- streaming

  console.log((await WebAssembly.compileStreaming(respond("application/wasm"))) instanceof WebAssembly.Module);
  const streamed = await WebAssembly.instantiateStreaming(Promise.resolve(respond("Application/WASM")), imports);
  console.log(streamed.instance.exports.f());
  await attempt("text/plain", WebAssembly.compileStreaming(respond("text/plain")));
  await attempt("with a parameter", WebAssembly.compileStreaming(respond("application/wasm; charset=utf-8")));
  await attempt("404", WebAssembly.compileStreaming(respond("application/wasm", 404)));
  await attempt("bytes", WebAssembly.compileStreaming(bytes));
  await attempt("rejected", WebAssembly.compileStreaming(Promise.reject(new RangeError("mine"))));
  const used = respond("application/wasm");
  await used.arrayBuffer();
  await attempt("used body", WebAssembly.compileStreaming(used));

  // ---- structured clone

  const cloned = structuredClone({ a: module, b: module });
  console.log(cloned.a instanceof WebAssembly.Module, cloned.a === cloned.b, cloned.a === module,
    new WebAssembly.Instance(cloned.a, imports).exports.f());
  const shared = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const other = structuredClone(shared);
  new Uint8Array(shared.buffer)[3] = 99;
  console.log(other instanceof WebAssembly.Memory, new Uint8Array(other.buffer)[3], shared.grow(1),
    other.buffer.byteLength);
  const refuse = async (value) => structuredClone(value);
  await attempt("clone unshared memory", refuse(new WebAssembly.Memory({ initial: 1 })));
  await attempt("clone instance", refuse(instance));
  await attempt("clone function", refuse(instance.exports.f));
}
main().then(() => console.log("done"));
