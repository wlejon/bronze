// Type reflection: type() of the WebAssembly objects, WebAssembly.Function and
// the types in a module's imports and exports.

const show = (label, value) => console.log(label, JSON.stringify(value));
function attempt(label, fn) {
  try {
    fn();
    console.log(label, "no error");
  } catch (e) {
    console.log(label, e.name);
  }
}

// ---- objects

const memory = new WebAssembly.Memory({ initial: 1, maximum: 3 });
show("memory", memory.type());
memory.grow(1);
show("grown", memory.type());
show("again", new WebAssembly.Memory(memory.type()).type());
const table = new WebAssembly.Table({ element: "anyfunc", initial: 2 });
show("table", table.type());
show("again", new WebAssembly.Table(table.type()).type());
const global = new WebAssembly.Global({ value: "i64", mutable: true }, 5n);
show("global", global.type());
show("again", new WebAssembly.Global(global.type()).type());
show("tag", new WebAssembly.Tag({ parameters: ["i32", "externref"] }).type());
attempt("receiver", () => WebAssembly.Memory.prototype.type.call(table));

// ---- functions

const sum = new WebAssembly.Function({ parameters: ["i32", "f64"], results: ["i32"] }, (a, b) => a + b);
console.log(sum(2, 3.75), sum("4", 1), sum.length, typeof sum);
console.log(sum instanceof WebAssembly.Function, sum instanceof Function,
  Object.getPrototypeOf(WebAssembly.Function.prototype) === Function.prototype);
show("function", sum.type());
console.log(sum.call(null, 1, 2), sum.apply(null, [3, 4]));
table.set(0, sum);
console.log(table.get(0) === sum, table.get(0)(10, 20));
attempt("plain function in a table", () => table.set(0, () => 1));
attempt("no function", () => new WebAssembly.Function({ parameters: [], results: [] }, 5));
attempt("bad type", () => new WebAssembly.Function({ parameters: ["int"], results: [] }, () => {}));
attempt("no results", () => new WebAssembly.Function({ parameters: [] }, () => {}));
attempt("without new", () => WebAssembly.Function({ parameters: [], results: [] }, () => {}));

// ---- modules: (import "m" "f" (func (param i32 i32) (result i32))) (memory (export "mem") 1 2)
// and the import exported as "f"

const built = new WebAssembly.Module(new Uint8Array([
  0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
  1, 7, 1, 0x60, 2, 0x7f, 0x7f, 1, 0x7f,
  2, 7, 1, 1, 0x6d, 1, 0x66, 0, 0,
  5, 4, 1, 1, 1, 2,
  7, 11, 2, 1, 0x66, 0, 0, 3, 0x6d, 0x65, 0x6d, 2, 0,
]));
for (const item of WebAssembly.Module.imports(built)) show(`${item.module}.${item.name} ${item.kind}`, item.type);
for (const item of WebAssembly.Module.exports(built)) show(`${item.name} ${item.kind}`, item.type);
const f = new WebAssembly.Function({ parameters: ["i32", "i32"], results: ["i32"] }, (a, b) => a * b);
const exported = new WebAssembly.Instance(built,{ m: { f } }).exports;
console.log(exported.f === f, exported.f(6, 7), exported.f instanceof WebAssembly.Function);
attempt("another type", () => new WebAssembly.Instance(built,{ m: { f: sum } }));
