// Calls between JS and WebAssembly: conversions, imports, traps, exceptions,
// references, the js-string builtins, and loops that compute.

const I32 = 0x7f;
const I64 = 0x7e;
const F32 = 0x7d;
const F64 = 0x7c;
const V128 = 0x7b;
const FUNCREF = 0x70;
const EXTERNREF = 0x6f;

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

// A module of one type for each function, imports first. `imports` are
// [module, name, params, results], `functions` are [name, params, results,
// locals, code]; `extra` maps other section ids to their contents.
function build(imports, functions, extra = {}, options = undefined) {
  const types = [...imports.map((i) => [i[2], i[3]]), ...functions.map((f) => [f[1], f[2]]), ...(extra.types ?? [])]
    .map(([p, r]) => [0x60, ...vec(p.map((t) => [t])), ...vec(r.map((t) => [t]))]);
  const sections = {
    1: vec(types),
    2: vec([...imports.map((i, n) => [...text(i[0]), ...text(i[1]), 0, ...leb(n)]), ...(extra.imports ?? [])]),
    3: vec(functions.map((f, n) => leb(imports.length + n))),
    7: vec([
      ...functions.map((f, n) => [...text(f[0]), 0, ...leb(imports.length + n)]),
      ...(extra.exports ?? []),
    ]),
    10: vec(functions.map((f) => {
      const all = [...vec(f[3]), ...f[4], 0x0b];
      return [...leb(all.length), ...all];
    })),
    ...extra.sections,
  };
  const bytes = [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0];
  for (const id of [1, 2, 3, 4, 5, 13, 6, 7, 8, 9, 10, 11]) {
    if (sections[id]) bytes.push(...section(id, sections[id]));
  }
  return new WebAssembly.Module(new Uint8Array(bytes), options);
}
const instantiate = (module, imports) => new WebAssembly.Instance(module, imports).exports;

function attempt(label, fn) {
  try {
    console.log(label, fn());
  } catch (e) {
    console.log(label, e instanceof WebAssembly.RuntimeError ? `trap: ${e.message}` : e.name);
  }
}

// ---- loops

const compute = instantiate(build([], [
  // The sum of 1..n, wrapping.
  ["sum", [I32], [I32], [[1, I32]], [
    0x03, 0x40,
    0x20, 1, 0x20, 0, 0x6a, 0x21, 1,
    0x20, 0, 0x41, 1, 0x6b, 0x22, 0, 0x0d, 0,
    0x0b,
    0x20, 1]],
  ["fib", [I32], [I64], [[2, I64]], [
    0x42, 1, 0x21, 2,
    0x03, 0x40,
    0x20, 2, 0x20, 1, 0x20, 2, 0x7c, 0x21, 2, 0x21, 1,
    0x20, 0, 0x41, 1, 0x6b, 0x22, 0, 0x0d, 0,
    0x0b,
    0x20, 1]],
]));
console.log(compute.sum(10), compute.sum(100000), String(compute.fib(90)));

// ---- conversions

const same = instantiate(build([], [I32, I64, F32, F64, EXTERNREF, FUNCREF].map((t, i) =>
  [["i32", "i64", "f32", "f64", "extern", "func"][i], [t], [t], [], [0x20, 0]])));
console.log(same.i32(2 ** 31), same.i32(-1.9), same.i32("12"), same.i32(), same.i32(null), same.i32(1e20));
console.log(same.f32(0.1) === Math.fround(0.1), same.f64(0.1), same.f64(), Object.is(same.f64(-0), -0));
console.log(same.i64(2n ** 63n) === -(2n ** 63n), same.i64("5") === 5n, same.i64(true) === 1n);
attempt("i64(1)", () => same.i64(1));
attempt("i64()", () => same.i64());
attempt("i32(1n)", () => same.i32(1n));
const object = { a: 1 };
console.log(same.extern(object) === object, same.extern(null), same.extern(), same.extern("s"), same.extern(5));
console.log(same.func(null), same.func(same.i32) === same.i32);
attempt("func(JS)", () => same.func(() => 1));
attempt("func()", () => same.func());
attempt("v128", () => instantiate(build([], [["v", [V128], [], [], []]])).v(1));

// ---- imports

const log = [];
const calls = instantiate(build([
  ["m", "take", [I32, F64, EXTERNREF], []],
  ["m", "give", [], [I32]],
  ["m", "pair", [], [I32, I64]],
], [
  ["take", [], [], [], [0x41, 7, 0x44, 0, 0, 0, 0, 0, 0, 0xf8, 0x3f, 0xd0, EXTERNREF, 0x10, 0]],
  ["give", [], [I32], [], [0x10, 1]],
  ["pair", [], [I32, I64], [], [0x10, 2]],
]), {
  m: {
    take(...args) { log.push(this === undefined, ...args); },
    give: () => result,
    pair: () => result,
  },
});
let result;
console.log(calls.take(), log.join(), log[3]);
result = "0x20";
console.log(calls.give());
result = new Set([3, 4n]);
{
  const [a, b] = calls.pair();
  console.log(Array.isArray(calls.pair()), a, b === 4n);
}
result = [1];
attempt("pair of one", () => calls.pair());
result = 5;
attempt("pair of a number", () => calls.pair());
result = 1n;
attempt("give a BigInt", () => calls.give());

// A thrown value comes through unchanged.
const thrower = instantiate(build([["m", "f", [], []]], [["run", [], [], [], [0x10, 0]]]), {
  m: { f() { throw object; } },
});
try {
  thrower.run();
} catch (e) {
  console.log(e === object);
}
// An exported function imported by another instance keeps its identity.
const relay = instantiate(build([["m", "sum", [I32], [I32]]], [["twice", [I32], [I32], [],
  [0x20, 0, 0x10, 0, 0x10, 0]]], { exports: [[...text("sum"), 0, 0]] }), { m: { sum: compute.sum } });
console.log(relay.sum === compute.sum, relay.twice(4));
attempt("import of another type", () =>
  instantiate(build([["m", "sum", [], []]], []), { m: { sum: compute.sum } }));

// ---- traps

const traps = instantiate(build([], [
  ["unreachable", [], [], [], [0x00]],
  ["div", [I32, I32], [I32], [], [0x20, 0, 0x20, 1, 0x6d]],
  ["trunc", [F64], [I32], [], [0x20, 0, 0xaa]],
  ["load", [I32], [I32], [], [0x20, 0, 0x28, 2, 0]],
  ["indirect", [I32], [], [], [0x20, 0, 0x11, 0, 0]],
  // A catch_all around a trap does not see it.
  ["guarded", [], [], [], [0x02, 0x40, 0x1f, 0x40, 1, 0x02, 0, 0x00, 0x0b, 0x0b]],
], {
  sections: {
    4: vec([[FUNCREF, 0, 1]]),
    5: vec([[0, 1]]),
    11: vec([[0, 0x41, 4, 0x0b, 4, 1, 2, 0, 0]]),
  },
}));
console.log(traps.load(4), traps.div(-7, 2), traps.trunc(-3.9));
attempt("unreachable", () => traps.unreachable());
attempt("div by zero", () => traps.div(1, 0));
attempt("div overflow", () => traps.div(-(2 ** 31), -1));
attempt("trunc NaN", () => traps.trunc(NaN));
attempt("load", () => traps.load(65533));
attempt("load(-1)", () => traps.load(-1));
attempt("null function", () => traps.indirect(0));
attempt("no function", () => traps.indirect(1));
attempt("guarded", () => traps.guarded());
attempt("start", () => instantiate(build([], [["f", [], [], [], [0x00]]], { sections: { 8: [0] } })));

// ---- exceptions

const tag = new WebAssembly.Tag({ parameters: ["i32"] });
const exceptions = instantiate(build([["m", "f", [], []]], [
  ["raise", [I32], [], [], [0x20, 0, 0x08, 0]],
  // What `f` threw, as the JSTag carries it.
  ["caught", [], [EXTERNREF], [],
    [0x02, EXTERNREF, 0x1f, 0x40, 1, 0x00, 1, 0, 0x10, 0, 0x0b, 0xd0, EXTERNREF, 0x0b]],
  // The payload of the module's own tag, thrown by `f`.
  ["payload", [], [I32], [], [0x02, I32, 0x1f, 0x40, 1, 0x00, 0, 0, 0x10, 0, 0x0b, 0x41, 0, 0x0b]],
], {
  types: [[[EXTERNREF], []]],
  imports: [[...text("m"), ...text("tag"), 4, 0, 1], [...text("m"), ...text("js"), 4, 0, 4]],
}), { m: { f() { if (thrown !== undefined) throw thrown; }, tag, js: WebAssembly.JSTag } });
let thrown;
try {
  exceptions.raise(9);
} catch (e) {
  console.log(e instanceof WebAssembly.Exception, e.is(tag), e.getArg(tag, 0));
}
thrown = object;
console.log(exceptions.caught() === object);
thrown = undefined;
console.log(exceptions.caught(), exceptions.payload());
thrown = new WebAssembly.Exception(tag, [33]);
console.log(exceptions.payload());
try {
  exceptions.caught();
} catch (e) {
  console.log(e === thrown);
}

// ---- js-string

const strings = build([
  ["wasm:js-string", "concat", [EXTERNREF, EXTERNREF], [EXTERNREF]],
  ["wasm:js-string", "length", [EXTERNREF], [I32]],
  ["wasm:js-string", "charCodeAt", [EXTERNREF, I32], [I32]],
  ["wasm:js-string", "substring", [EXTERNREF, I32, I32], [EXTERNREF]],
  ["wasm:js-string", "compare", [EXTERNREF, EXTERNREF], [I32]],
  ["wasm:js-string", "fromCodePoint", [I32], [EXTERNREF]],
], [
  ["greet", [EXTERNREF], [EXTERNREF], [], [0x23, 0, 0x20, 0, 0x10, 0]],
  ["length", [EXTERNREF], [I32], [], [0x20, 0, 0x10, 1]],
  ["at", [EXTERNREF, I32], [I32], [], [0x20, 0, 0x20, 1, 0x10, 2]],
  ["part", [EXTERNREF, I32, I32], [EXTERNREF], [], [0x20, 0, 0x20, 1, 0x20, 2, 0x10, 3]],
  ["compare", [EXTERNREF, EXTERNREF], [I32], [], [0x20, 0, 0x20, 1, 0x10, 4]],
  ["point", [I32], [EXTERNREF], [], [0x20, 0, 0x10, 5]],
], { imports: [[...text("text"), ...text("hello "), 3, EXTERNREF, 0]] },
{ builtins: ["js-string"], importedStringConstants: "text" });
console.log(WebAssembly.Module.imports(strings).length);
const s = instantiate(strings);
console.log(s.greet("world"), s.length("abcd"), s.at("abc", 1), s.part("abcdef", 2, 4), s.part("abc", 2, 1) === "");
console.log(s.compare("a", "b"), s.compare("b", "a"), s.compare("a", "a"), s.point(0x1f600) === "\u{1f600}");
attempt("length(5)", () => s.length(5));
attempt("at(3)", () => s.at("abc", 3));
attempt("wrong signature", () => build([["wasm:js-string", "length", [I32], [I32]]], [], {}, { builtins: ["js-string"] }));
