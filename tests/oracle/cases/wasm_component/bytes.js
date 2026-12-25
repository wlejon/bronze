// Components put together a byte at a time: `values`, `imports` and `hello`.

const utf8 = new TextEncoder();
const leb = (n) => (n < 0x80 ? [n] : [(n & 0x7f) | 0x80, ...leb(n >>> 7)]);
const str = (text) => {
  const bytes = utf8.encode(text);
  return [...leb(bytes.length), ...bytes];
};
const vec = (...items) => [...leb(items.length), ...items.flat()];
const section = (id, ...items) => {
  const body = vec(...items);
  return [id, ...leb(body.length), ...body];
};
const nested = (id, bytes) => [id, ...leb(bytes.length), ...bytes];

const core = (...sections) => [0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...sections.flat()];
const component = (...sections) => [0, 0x61, 0x73, 0x6d, 0x0d, 0, 1, 0, ...sections.flat()];

const I32 = 0x7f;
const I64 = 0x7e;
const coreFunc = (params, results) => [0x60, ...vec(...params.map((p) => [p])), ...vec(...results.map((r) => [r]))];
const body = (locals, ...code) => {
  const all = [...(locals ? [1, locals, I32] : [0]), ...code, 0x0b];
  return [...leb(all.length), ...all];
};
const exportFunc = (name, index) => [...str(name), 0, index];

const name = (text) => [0, ...str(text)];
const aliasCore = (sort, instance, text) => [0, sort, 1, instance, ...str(text)];
const alias = (sort, instance, text) => [sort, 0, instance, ...str(text)];
const func = (params, result) =>
  [0x40, ...vec(...params.map(([label, type]) => [...str(label), type])), ...(result === null ? [1, 0] : [0, result])];
const lift = (index, type, ...options) => [0, 0, index, ...vec(...options), type];
const lower = (index, ...options) => [1, 0, index, ...vec(...options)];
const MEMORY = [3, 0];
const REALLOC = [4, 0];
const exported = (text, sort, index) => [...name(text), sort, index, 0];

// A memory, an allocator that never frees, and functions that answer with what
// they are given.
const library = core(
  section(1,
    coreFunc([I32, I32], [I32]), coreFunc([I32, I32, I32, I32], [I32]), coreFunc([I32], [I32]),
    coreFunc([I64], [I64]), coreFunc([I32, I64], [I64]), coreFunc([I32], []), coreFunc([], [I32])),
  section(3, [1], [2], [3], [4], [0], [5], [6]),
  section(5, [0, 1]),
  section(6, [I32, 1, 0x41, 0x80, 0x08, 0x0b], [I32, 1, 0x41, 0, 0x0b]),
  section(7, [...str('memory'), 2, 0], exportFunc('realloc', 0), exportFunc('same', 1), exportFunc('long', 2),
    exportFunc('join', 3), exportFunc('echo', 4), exportFunc('destroy', 5), exportFunc('dropped', 6)),
  section(10,
    body(0, 0x23, 0, 0x23, 0, 0x20, 3, 0x6a, 0x41, 7, 0x6a, 0x41, 0x78, 0x71, 0x24, 0),
    body(0, 0x20, 0),
    body(0, 0x20, 0),
    body(0, 0x20, 1),
    body(0, 0x41, 8, 0x20, 0, 0x36, 2, 0, 0x41, 8, 0x20, 1, 0x36, 2, 4, 0x41, 8),
    body(0, 0x23, 1, 0x41, 1, 0x6a, 0x24, 1),
    body(0, 0x23, 1)),
);
const instanceOfLibrary = section(2, [0, 0, 0]);

// (module (import "" "new" (func (param i32) (result i32)))
//   (func (export "make") (param i32) (result i32) (call 0 (local.get 0))))
const maker = core(
  section(1, coreFunc([I32], [I32])),
  section(2, [...str(''), ...str('new'), 0, 0]),
  section(3, [0]),
  section(7, exportFunc('make', 1)),
  section(10, body(0, 0x20, 0, 0x10, 0)),
);

// Exports the function it imports.
const passing = component(
  section(7, func([['x', 0x74]], 0x74)),
  section(10, [...name('f'), 1, 0]),
  section(11, exported('g', 1, 0)),
);

// Values of every kind, in and out again; a resource `counter`.
export const values = new Uint8Array(component(
  nested(1, library),
  instanceOfLibrary,
  section(6, aliasCore(2, 0, 'memory'), aliasCore(0, 0, 'realloc'), aliasCore(0, 0, 'same'), aliasCore(0, 0, 'long'),
    aliasCore(0, 0, 'join'), aliasCore(0, 0, 'echo'), aliasCore(0, 0, 'destroy'), aliasCore(0, 0, 'dropped')),
  section(7,
    /* 0 */ [0x3f, 0x7f, 1, 5],
    /* 1 */ [0x69, 0],
    /* 2 */ [0x68, 0],
    /* 3 */ func([['x', 0x73]], 0x73),
    /* 4 */ [0x6d, ...vec(str('red'), str('green'))],
    /* 5 */ [0x6e, ...vec(str('a-b'), str('c'))],
    /* 6 */ [0x71, ...vec([...str('nothing'), 0, 0], [...str('number'), 1, 0x76, 0], [...str('big'), 1, 0x77, 0])],
    /* 7 */ [0x6b, 0x73],
    /* 8 */ [0x6b, 7],
    /* 9 */ [0x6a, 1, 0x79, 1, 0x73],
    /* 10 */ [0x6f, ...vec([0x7d], [0x78])],
    /* 11 */ [0x70, 0x7b],
    /* 12 */ [0x70, 0x73],
    /* 13 */ [0x72, ...vec([...str('color'), 4], [...str('marks'), 5], [...str('shape'), 6], [...str('name'), 8],
      [...str('outcome'), 9], [...str('pair'), 10], [...str('nums'), 11], [...str('words'), 12],
      [...str('letter'), 0x74], [...str('ratio'), 0x75])],
    /* 14 */ func([['x', 13]], 13),
    /* 15 */ func([['x', 0x74]], 0x74),
    /* 16 */ func([['x', 4]], 4),
    /* 17 */ func([['x', 0x78]], 0x78),
    /* 18 */ func([['x', 6]], 0x77),
    /* 19 */ func([['value', 0x79]], 1),
    /* 20 */ func([['self', 2]], 0x79),
    /* 21 */ func([], 0x79)),
  section(8, [2, 0], lift(4, 3, MEMORY, REALLOC), lift(1, 14, MEMORY, REALLOC), lift(1, 15), lift(1, 16), lift(2, 17),
    lift(3, 18), lift(6, 21)),
  nested(1, maker),
  section(2, [1, ...vec(exportFunc('new', 7))], [0, 1, ...vec([...str(''), 0x12, 1])]),
  section(6, aliasCore(0, 2, 'make')),
  section(8, lift(8, 19), lift(1, 20)),
  nested(4, passing),
  section(5, [0, 0, ...vec([...str('f'), 1, 2])]),
  section(11, exported('echo', 1, 0), exported('all', 1, 1), exported('letter', 1, 2), exported('color', 1, 3),
    exported('long', 1, 4), exported('join', 1, 5), exported('dropped', 1, 6), exported('counter', 3, 0),
    exported('[constructor]counter', 1, 7), exported('[method]counter.value', 1, 8),
    exported('test:nested/iface@0.1.0', 5, 0)),
));

// (func (export "run") (result i32) (local $thing i32)
//   (call $log (i32.const 32) (i32.const 2))
//   (local.set $thing (call $make))
//   (call $get (local.get $thing) (i32.const 16))
//   (call $drop (local.get $thing))
//   the result's case times 1000, plus its number or the length of its text)
const user = core(
  section(1, coreFunc([I32, I32], []), coreFunc([], [I32]), coreFunc([I32], [])),
  section(2, [...str(''), ...str('log'), 0, 0], [...str(''), ...str('make'), 0, 1], [...str(''), ...str('get'), 0, 0],
    [...str(''), ...str('drop'), 0, 2], [...str('a'), ...str('memory'), 2, 0, 1]),
  section(3, [1]),
  section(7, exportFunc('run', 4)),
  section(10, body(1,
    0x41, 0x20, 0x41, 2, 0x10, 0,
    0x10, 1, 0x21, 0,
    0x20, 0, 0x41, 0x10, 0x10, 2,
    0x20, 0, 0x10, 3,
    0x41, 0x10, 0x2d, 0, 0, 0x41, 0xe8, 0x07, 0x6c,
    0x41, 0x10, 0x2d, 0, 0, 0x41, 4, 0x6c, 0x28, 2, 20, 0x6a)),
  section(11, [0, 0x41, 0x20, 0x0b, ...str('hi')]),
);

// Imports a function and an interface with a resource.
export const imports = new Uint8Array(component(
  section(7,
    /* 0 */ [0x42, ...vec(
      [4, ...name('thing'), 3, 1],
      [1, 0x69, 0],
      [1, ...func([], 1)],
      [4, ...name('[constructor]thing'), 1, 2],
      [1, 0x68, 0],
      [1, 0x6a, 1, 0x79, 1, 0x73],
      [1, ...func([['self', 3]], 4)],
      [4, ...name('[method]thing.get'), 1, 5])],
    /* 1 */ func([['text', 0x73]], null)),
  section(10, [...name('my:pkg/things@1.2.0'), 5, 0], [...name('log'), 1, 1]),
  section(6, alias(1, 0, '[constructor]thing'), alias(1, 0, '[method]thing.get'), alias(3, 0, 'thing')),
  nested(1, library),
  instanceOfLibrary,
  section(6, aliasCore(2, 0, 'memory'), aliasCore(0, 0, 'realloc')),
  section(8, lower(0, MEMORY), lower(1), lower(2, MEMORY, REALLOC), [3, 2]),
  nested(1, user),
  section(2, [1, ...vec(exportFunc('log', 1), exportFunc('make', 2), exportFunc('get', 3), exportFunc('drop', 4))],
    [0, 1, ...vec([...str(''), 0x12, 1], [...str('a'), 0x12, 0])]),
  section(6, aliasCore(0, 2, 'run')),
  section(7, /* 3 */ func([], 0x79)),
  section(8, lift(5, 3)),
  section(11, exported('run', 1, 3)),
));

// (func (export "run") (result i32) (local $out i32)
//   (local.set $out (call $out))
//   (call $write (local.get $out) (i32.const 32) (i32.const 6) (i32.const 16))
//   (call $drop (local.get $out))
//   (i32.const 0))
const writer = core(
  section(1, coreFunc([], [I32]), coreFunc([I32, I32, I32, I32], []), coreFunc([I32], [])),
  section(2, [...str(''), ...str('out'), 0, 0], [...str(''), ...str('write'), 0, 1], [...str(''), ...str('drop'), 0, 2],
    [...str('a'), ...str('memory'), 2, 0, 1]),
  section(3, [0]),
  section(7, exportFunc('run', 3)),
  section(10, body(1, 0x10, 0, 0x21, 0, 0x20, 0, 0x41, 0x20, 0x41, 6, 0x41, 0x10, 0x10, 1, 0x20, 0, 0x10, 2, 0x41, 0)),
  section(11, [0, 0x41, 0x20, 0x0b, ...str('hello\n')]),
);
const outer = (index) => [2, 3, 2, 1, index];

// A command of wasi:cli that writes a line, as a toolchain lays one out.
export const hello = new Uint8Array(component(
  section(7, /* 0 */ [0x42, ...vec([4, ...name('error'), 3, 1])]),
  section(10, [...name('wasi:io/error@0.2.0'), 5, 0]),
  section(6, /* type 1 */ alias(3, 0, 'error')),
  section(7, /* 2 */ [0x42, ...vec(
    outer(1),
    [4, ...name('error'), 3, 0, 0],
    [4, ...name('output-stream'), 3, 1],
    [1, 0x69, 1],
    [1, 0x71, ...vec([...str('last-operation-failed'), 1, 3, 0], [...str('closed'), 0, 0])],
    [4, ...name('stream-error'), 3, 0, 4],
    [1, 0x68, 2],
    [1, 0x70, 0x7d],
    [1, 0x6a, 0, 1, 5],
    [1, ...func([['self', 6], ['contents', 7]], 8)],
    [4, ...name('[method]output-stream.blocking-write-and-flush'), 1, 9])]),
  section(10, [...name('wasi:io/streams@0.2.0'), 5, 2]),
  section(6, /* type 3 */ alias(3, 1, 'output-stream')),
  section(7, /* 4 */ [0x42, ...vec(
    outer(3),
    [4, ...name('output-stream'), 3, 0, 0],
    [1, 0x69, 1],
    [1, ...func([], 2)],
    [4, ...name('get-stdout'), 1, 3])]),
  section(10, [...name('wasi:cli/stdout@0.2.0'), 5, 4]),
  section(6, alias(1, 2, 'get-stdout'), alias(1, 1, '[method]output-stream.blocking-write-and-flush')),
  nested(1, library),
  instanceOfLibrary,
  section(6, aliasCore(2, 0, 'memory'), aliasCore(0, 0, 'realloc')),
  section(8, lower(0), lower(1, MEMORY, REALLOC), [3, 3]),
  nested(1, writer),
  section(2, [1, ...vec(exportFunc('out', 1), exportFunc('write', 2), exportFunc('drop', 3))],
    [0, 1, ...vec([...str(''), 0x12, 1], [...str('a'), 0x12, 0])]),
  section(6, aliasCore(0, 2, 'run')),
  section(7, /* 5 */ [0x6a, 0, 0], /* 6 */ func([], 5)),
  section(8, lift(4, 6)),
  section(5, [1, ...vec([...name('run'), 1, 2])]),
  section(11, exported('wasi:cli/run@0.2.0', 5, 3)),
));
