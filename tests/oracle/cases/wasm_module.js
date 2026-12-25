// WebAssembly.Module, Instance, validate, the error classes and the shape of
// the namespace, on modules built a byte at a time.

const I32 = 0x7f;
const FUNCREF = 0x70;

function leb(n) {
  const out = [];
  do {
    let b = n % 128;
    n = Math.floor(n / 128);
    if (n > 0) b += 128;
    out.push(b);
  } while (n > 0);
  return out;
}
const vec = (items) => [...leb(items.length), ...items.flat()];
const text = (s) => [...leb(s.length), ...Array.from(s, (c) => c.charCodeAt(0))];
const section = (id, bytes) => [id, ...leb(bytes.length), ...bytes];
const type = (params, results) => [0x60, ...vec(params.map((t) => [t])), ...vec(results.map((t) => [t]))];
function body(locals, code) {
  const all = [...vec(locals), ...code, 0x0b];
  return [...leb(all.length), ...all];
}
const wasm = (...sections) => new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...sections.flat()]);

function attempt(label, fn) {
  try {
    fn();
    console.log(label, "no error");
  } catch (e) {
    console.log(label, e.name, e instanceof Error);
  }
}

// ---- the namespace

console.log(Object.prototype.toString.call(WebAssembly), globalThis.WebAssembly === WebAssembly);
console.log(Object.keys(WebAssembly).sort().join(","));
for (const name of ["Module", "Instance", "Memory", "Table", "Global", "Tag", "Exception"]) {
  const d = Object.getOwnPropertyDescriptor(WebAssembly, name);
  console.log(name, d.writable, d.enumerable, d.configurable, d.value.length, d.value.name,
    d.value.prototype[Symbol.toStringTag], d.value.prototype.constructor === d.value);
}
for (const name of ["CompileError", "LinkError", "RuntimeError"]) {
  const E = WebAssembly[name];
  const e = new E("boom", { cause: 7 });
  console.log(e instanceof E, e instanceof Error, e.name, e.message, e.cause, String(e), E.length,
    E("bare") instanceof E, typeof e.stack);
}
{
  const d = Object.getOwnPropertyDescriptor(WebAssembly.Instance.prototype, "exports");
  console.log(d.get.name, d.set, d.enumerable, d.configurable);
}

// ---- modules

const addBytes = wasm(
  section(0, [...text("note"), 1, 2, 3]),
  section(1, vec([type([I32, I32], [I32])])),
  section(3, vec([[0]])),
  section(7, vec([[...text("add"), 0, 0], [...text("plus"), 0, 0]])),
  section(10, vec([body([], [0x20, 0, 0x20, 1, 0x6a])])),
  section(0, [...text("note"), 9]),
);
const add = new WebAssembly.Module(addBytes);
console.log(Object.prototype.toString.call(add), JSON.stringify(WebAssembly.Module.exports(add)));
console.log(JSON.stringify(WebAssembly.Module.imports(add)));
const notes = WebAssembly.Module.customSections(add, "note");
console.log(notes.map((b) => `${b instanceof ArrayBuffer}:${new Uint8Array(b).join()}`).join(" "));
console.log(WebAssembly.Module.customSections(add, "none").length);

console.log(WebAssembly.validate(addBytes), WebAssembly.validate(addBytes.buffer),
  WebAssembly.validate(new DataView(addBytes.buffer)), WebAssembly.validate(addBytes.slice(0, 20)),
  WebAssembly.validate(new Uint8Array(0)));
attempt("validate(5)", () => WebAssembly.validate(5));
attempt("Module()", () => new WebAssembly.Module());
attempt("Module without new", () => WebAssembly.Module(addBytes));
attempt("Module(empty)", () => new WebAssembly.Module(new Uint8Array(0)));
attempt("Module(garbage)", () => new WebAssembly.Module(new Uint8Array([1, 2, 3, 4])));
attempt("Module(ill-typed)", () => new WebAssembly.Module(wasm(
  section(1, vec([type([], [I32])])), section(3, vec([[0]])), section(10, vec([body([], [])])))));
attempt("exports({})", () => WebAssembly.Module.exports({}));
attempt("customSections(m)", () => WebAssembly.Module.customSections(add));

// ---- instances

const instance = new WebAssembly.Instance(add);
const exported = instance.exports;
console.log(instance instanceof WebAssembly.Instance, exported === instance.exports,
  Object.getPrototypeOf(exported), Object.isFrozen(exported), Object.keys(exported).join());
console.log(exported.add(2, 3), exported.add === exported.plus, exported.add.name, exported.add.length,
  typeof exported.add);
attempt("new add", () => new exported.add(1, 2));
attempt("Instance({})", () => new WebAssembly.Instance({}));
attempt("exports getter", () => Object.getOwnPropertyDescriptor(WebAssembly.Instance.prototype, "exports").get.call({}));

// A subclass's instances have its prototype.
class MyModule extends WebAssembly.Module {
  count() {
    return WebAssembly.Module.exports(this).length;
  }
}
const mine = new MyModule(addBytes);
console.log(mine instanceof MyModule, mine instanceof WebAssembly.Module, mine.count());

// ---- imports

const importing = new WebAssembly.Module(wasm(
  section(1, vec([type([], [])])),
  section(2, vec([
    [...text("m"), ...text("f"), 0, 0],
    [...text("m"), ...text("g"), 3, I32, 0],
    [...text("m"), ...text("mem"), 2, 0, 1],
    [...text("m"), ...text("tab"), 1, FUNCREF, 0, 1],
    [...text("m"), ...text("t"), 4, 0, 0],
  ])),
  section(7, vec([
    [...text("f"), 0, 0], [...text("g"), 3, 0], [...text("mem"), 2, 0], [...text("tab"), 1, 0], [...text("t"), 4, 0],
  ])),
));
console.log(JSON.stringify(WebAssembly.Module.imports(importing)));
console.log(WebAssembly.Module.exports(importing).map((e) => `${e.name}:${e.kind}`).join(" "));

const f = () => {};
const memory = new WebAssembly.Memory({ initial: 1 });
const table = new WebAssembly.Table({ element: "anyfunc", initial: 1 });
const tag = new WebAssembly.Tag({ parameters: [] });
const good = { f, g: 5, mem: memory, tab: table, t: tag };
const link = (m) => new WebAssembly.Instance(importing, { m });
attempt("no imports", () => new WebAssembly.Instance(importing));
attempt("imports 5", () => new WebAssembly.Instance(importing, 5));
attempt("no m", () => new WebAssembly.Instance(importing, {}));
attempt("bad f", () => link({ ...good, f: 1 }));
attempt("bad g", () => link({ ...good, g: "5" }));
attempt("bad g type", () => link({ ...good, g: new WebAssembly.Global({ value: "f32" }, 1) }));
attempt("bad g mutable", () => link({ ...good, g: new WebAssembly.Global({ value: "i32", mutable: true }, 1) }));
attempt("bad mem", () => link({ ...good, mem: {} }));
attempt("small mem", () => link({ ...good, mem: new WebAssembly.Memory({ initial: 0 }) }));
attempt("bad tab", () => link({ ...good, tab: null }));
attempt("bad t", () => link({ ...good, t: new WebAssembly.Tag({ parameters: ["i32"] }) }));
attempt("getter", () => link({ ...good, get f() { throw new RangeError("mine"); } }));

const linked = link(good).exports;
console.log(linked.mem === memory, linked.tab === table, linked.t === tag, linked.g.value,
  linked.g instanceof WebAssembly.Global, linked.f === f, linked.f.name);
// An exported function goes back in as itself.
console.log(link({ ...good, f: linked.f }).exports.f === linked.f);
