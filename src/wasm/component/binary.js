// The component binary format: bytes to a list of definitions, in the order
// they are to be carried out in. Nothing is resolved here: an index stays a
// number until an instance is made (instance.js), as a type may name a resource
// that every instance has its own of.

const fail = (message) => {
  throw new WebAssembly.CompileError(`component: ${message}`);
};

const utf8 = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });

const PRIMITIVES = {
  0x7f: 'bool', 0x7e: 's8', 0x7d: 'u8', 0x7c: 's16', 0x7b: 'u16', 0x7a: 's32', 0x79: 'u32',
  0x78: 's64', 0x77: 'u64', 0x76: 'f32', 0x75: 'f64', 0x74: 'char', 0x73: 'string',
};
const SORTS = ['core', 'func', 'value', 'type', 'component', 'instance'];
const CORE_SORTS = {
  0x00: 'core func', 0x01: 'core table', 0x02: 'core memory', 0x03: 'core global', 0x04: 'core tag',
  0x10: 'core type', 0x11: 'core module', 0x12: 'core instance',
};

class Reader {
  constructor(bytes, at, end) {
    this.bytes = bytes;
    this.at = at;
    this.end = end;
  }
  get done() {
    return this.at >= this.end;
  }
  byte() {
    if (this.at >= this.end) fail(`unexpected end at offset ${this.at}`);
    return this.bytes[this.at++];
  }
  peek() {
    if (this.at >= this.end) fail(`unexpected end at offset ${this.at}`);
    return this.bytes[this.at];
  }
  u32() {
    let value = 0;
    let scale = 1;
    for (let i = 0; i < 5; i++) {
      const byte = this.byte();
      value += (byte & 0x7f) * scale;
      if (byte < 0x80) {
        if (value > 0xffffffff) break;
        return value;
      }
      scale *= 128;
    }
    return fail(`invalid integer before offset ${this.at}`);
  }
  // An integer nothing asks the value of.
  skipLeb() {
    for (let i = 0; i < 10; i++) if (this.byte() < 0x80) return;
    fail(`invalid integer before offset ${this.at}`);
  }
  take(count) {
    if (count > this.end - this.at) fail(`unexpected end at offset ${this.at}`);
    const from = this.at;
    this.at += count;
    return this.bytes.subarray(from, this.at);
  }
  name() {
    const bytes = this.take(this.u32());
    try {
      return utf8.decode(bytes);
    } catch {
      return fail(`invalid UTF-8 before offset ${this.at}`);
    }
  }
  vector(read) {
    const count = this.u32();
    if (count > this.end - this.at) fail(`a list longer than its section at offset ${this.at}`);
    const made = [];
    for (let i = 0; i < count; i++) made.push(read(this));
    return made;
  }
  optional(read) {
    const has = this.byte();
    if (has > 1) fail(`invalid option ${has} at offset ${this.at - 1}`);
    return has === 1 ? read(this) : null;
  }
}

// ---------------------------------------------------------------- Names, sorts

function readExternName(r) {
  const form = r.byte();
  if (form > 2) fail(`invalid name at offset ${r.at - 1}`);
  const name = r.name();
  // The rest of the version, when the name holds only what decides.
  if (form === 2) r.name();
  return name;
}

function readCoreSort(r) {
  const sort = r.byte();
  return CORE_SORTS[sort] ?? fail(`unknown core sort 0x${sort.toString(16)} at offset ${r.at - 1}`);
}

function readSort(r) {
  const sort = SORTS[r.byte()] ?? fail(`unknown sort at offset ${r.at - 1}`);
  return sort === 'core' ? readCoreSort(r) : sort;
}

const readSortIndex = (r) => ({ sort: readSort(r), index: r.u32() });

// ---------------------------------------------------------------- Core types
//
// WebAssembly itself checks these when modules meet; here they are only read
// past.

function skipCoreValueType(r) {
  const type = r.byte();
  if (type === 0x63 || type === 0x64) r.skipLeb();
}

function skipLimits(r) {
  const flags = r.byte();
  r.skipLeb();
  if ((flags & 1) !== 0) r.skipLeb();
  if ((flags & 8) !== 0) r.skipLeb();
}

function skipCoreExtern(r) {
  switch (r.byte()) {
    case 0x00: return void r.u32();
    case 0x01: skipCoreValueType(r); return skipLimits(r);
    case 0x02: return skipLimits(r);
    case 0x03: skipCoreValueType(r); return void r.byte();
    case 0x04: r.byte(); return void r.u32();
    default: return fail(`unknown core import at offset ${r.at - 1}`);
  }
}

function skipCoreType(r) {
  const form = r.byte();
  if (form === 0x60) {
    r.vector(skipCoreValueType);
    r.vector(skipCoreValueType);
    return;
  }
  if (form !== 0x50) fail(`unsupported core type 0x${form.toString(16)} at offset ${r.at - 1}`);
  r.vector((d) => {
    switch (d.byte()) {
      case 0x00: d.name(); d.name(); return skipCoreExtern(d);
      case 0x01: return skipCoreType(d);
      case 0x02: d.byte(); d.byte(); d.u32(); return void d.u32();
      case 0x03: d.name(); return skipCoreExtern(d);
      default: return fail(`unknown declaration of a module type at offset ${d.at - 1}`);
    }
  });
}

// ---------------------------------------------------------------- Types

// A primitive's name, or the index of a type.
function readValueType(r) {
  const byte = r.peek();
  if ((byte & 0xc0) !== 0x40) return r.u32();
  r.at++;
  return PRIMITIVES[byte] ?? fail(`unsupported value type 0x${byte.toString(16)} at offset ${r.at - 1}`);
}

const readField = (r) => {
  const name = r.name();
  return { name, type: readValueType(r) };
};

function readCase(r) {
  const name = r.name();
  const type = r.optional(readValueType);
  if (r.byte() !== 0) fail(`invalid variant case at offset ${r.at - 1}`);
  return { name, type };
}

function readFunctionType(r) {
  const params = r.vector(readField);
  const form = r.byte();
  if (form === 0x00) return { kind: 'func', params, result: readValueType(r) };
  if (form !== 0x01 || r.byte() !== 0x00) fail(`unsupported results of a function at offset ${r.at - 1}`);
  return { kind: 'func', params, result: null };
}

function readType(r) {
  const form = r.byte();
  if (form in PRIMITIVES) return { kind: 'alias', type: PRIMITIVES[form] };
  switch (form) {
    case 0x72: return { kind: 'record', fields: r.vector(readField) };
    case 0x71: return { kind: 'variant', cases: r.vector(readCase) };
    case 0x70: return { kind: 'list', element: readValueType(r) };
    case 0x6f: return { kind: 'tuple', types: r.vector(readValueType) };
    case 0x6e: return { kind: 'flags', names: r.vector((l) => l.name()) };
    case 0x6d: return { kind: 'enum', names: r.vector((l) => l.name()) };
    case 0x6b: return { kind: 'option', type: readValueType(r) };
    case 0x6a: {
      const ok = r.optional(readValueType);
      return { kind: 'result', ok, err: r.optional(readValueType) };
    }
    case 0x69: return { kind: 'own', resource: r.u32() };
    case 0x68: return { kind: 'borrow', resource: r.u32() };
    case 0x40: return readFunctionType(r);
    case 0x41: return { kind: 'component', declarations: r.vector(readDeclaration) };
    case 0x42: return { kind: 'instance', declarations: r.vector(readDeclaration) };
    case 0x3f:
      if (r.byte() !== 0x7f) fail(`unsupported representation of a resource at offset ${r.at - 1}`);
      return { kind: 'resource', destructor: r.optional((o) => o.u32()) };
    default: return fail(`unsupported type 0x${form.toString(16)} at offset ${r.at - 1}`);
  }
}

// { sort, index } of the type described, a type's with `bound`: "eq", or "sub"
// for a new resource.
function readExternType(r) {
  switch (r.byte()) {
    case 0x00:
      if (r.byte() !== 0x11) fail(`invalid module type at offset ${r.at - 1}`);
      return { sort: 'core module', index: r.u32() };
    case 0x01: return { sort: 'func', index: r.u32() };
    case 0x02: return fail('imported and exported values are not supported');
    case 0x03: {
      const bound = r.byte();
      if (bound === 0x00) return { sort: 'type', bound: 'eq', index: r.u32() };
      if (bound === 0x01) return { sort: 'type', bound: 'sub', index: -1 };
      return fail(`unknown bound of a type at offset ${r.at - 1}`);
    }
    case 0x04: return { sort: 'component', index: r.u32() };
    case 0x05: return { sort: 'instance', index: r.u32() };
    default: return fail(`unknown kind of import at offset ${r.at - 1}`);
  }
}

function readDeclaration(r) {
  switch (r.byte()) {
    case 0x00: skipCoreType(r); return { op: 'core type' };
    case 0x01: return { op: 'type', type: readType(r) };
    case 0x02: return readAlias(r);
    case 0x03: {
      const name = readExternName(r);
      return { op: 'import', name, type: readExternType(r) };
    }
    case 0x04: {
      const name = readExternName(r);
      return { op: 'export', name, type: readExternType(r) };
    }
    default: return fail(`unknown declaration at offset ${r.at - 1}`);
  }
}

// ---------------------------------------------------------------- Definitions

function readAlias(r) {
  const sort = readSort(r);
  const target = r.byte();
  const first = r.u32();
  switch (target) {
    case 0x00: return { op: 'alias', sort, instance: first, name: r.name() };
    case 0x01: return { op: 'core alias', sort, instance: first, name: r.name() };
    case 0x02: return { op: 'outer alias', sort, count: first, index: r.u32() };
    default: return fail(`unknown alias at offset ${r.at}`);
  }
}

function readCoreInstance(r) {
  const form = r.byte();
  if (form === 0x00) {
    const module = r.u32();
    const args = r.vector((a) => {
      const name = a.name();
      if (a.byte() !== 0x12) fail(`invalid argument of a module at offset ${a.at - 1}`);
      return { name, index: a.u32() };
    });
    return { op: 'core instantiate', module, args };
  }
  if (form !== 0x01) fail(`unknown core instance at offset ${r.at - 1}`);
  return {
    op: 'core exports',
    items: r.vector((e) => {
      const name = e.name();
      const sort = readCoreSort(e);
      return { name, sort, index: e.u32() };
    }),
  };
}

function readInstance(r) {
  const form = r.byte();
  const readItem = (readName) => (a) => {
    const name = readName(a);
    return { name, ...readSortIndex(a) };
  };
  if (form === 0x00) {
    const component = r.u32();
    return { op: 'instantiate', component, args: r.vector(readItem((a) => a.name())) };
  }
  if (form !== 0x01) fail(`unknown instance at offset ${r.at - 1}`);
  return { op: 'exports', items: r.vector(readItem(readExternName)) };
}

function readOptions(r) {
  const options = { encoding: 'utf8', memory: null, realloc: null, postReturn: null };
  r.vector((o) => {
    const option = o.byte();
    switch (option) {
      case 0x00: options.encoding = 'utf8'; break;
      case 0x01: options.encoding = 'utf16'; break;
      case 0x02: options.encoding = 'latin1+utf16'; break;
      case 0x03: options.memory = o.u32(); break;
      case 0x04: options.realloc = o.u32(); break;
      case 0x05: options.postReturn = o.u32(); break;
      default: fail(`unsupported canonical option 0x${option.toString(16)} at offset ${o.at - 1}`);
    }
  });
  return options;
}

function readCanonical(r) {
  const form = r.byte();
  switch (form) {
    case 0x00: {
      if (r.byte() !== 0x00) fail(`invalid lift at offset ${r.at - 1}`);
      const func = r.u32();
      const options = readOptions(r);
      return { op: 'lift', func, options, type: r.u32() };
    }
    case 0x01: {
      if (r.byte() !== 0x00) fail(`invalid lower at offset ${r.at - 1}`);
      const func = r.u32();
      return { op: 'lower', func, options: readOptions(r) };
    }
    case 0x02: return { op: 'resource.new', type: r.u32() };
    case 0x03: return { op: 'resource.drop', type: r.u32() };
    case 0x04: return { op: 'resource.rep', type: r.u32() };
    default:
      return fail(`unsupported canonical function 0x${form.toString(16)} at offset ${r.at - 1}`);
  }
}

function readImport(r) {
  const name = readExternName(r);
  return { op: 'import', name, type: readExternType(r) };
}

function readExport(r) {
  const name = readExternName(r);
  const item = readSortIndex(r);
  r.optional(readExternType);
  return { op: 'export', name, ...item };
}

const HEADER = [0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00];

export function isComponent(bytes) {
  return bytes.length >= 8 && HEADER.every((byte, i) => bytes[i] === byte);
}

function readComponent(r) {
  const header = r.take(8);
  if (!isComponent(header)) fail('the bytes are not of a component');
  const definitions = [];
  const all = (read) => (section) => {
    for (const one of section.vector(read)) definitions.push(one);
  };
  const sections = {
    1: (section) => {
      definitions.push({ op: 'core module', bytes: section.take(section.end - section.at), module: null });
    },
    2: all(readCoreInstance),
    3: all((t) => {
      skipCoreType(t);
      return { op: 'core type' };
    }),
    4: (section) => {
      definitions.push({ op: 'component', component: readComponent(section) });
    },
    5: all(readInstance),
    6: all(readAlias),
    7: all((t) => ({ op: 'type', type: readType(t) })),
    8: all(readCanonical),
    10: all(readImport),
    11: all(readExport),
  };
  while (!r.done) {
    const id = r.byte();
    const size = r.u32();
    const start = r.at;
    r.take(size);
    if (id === 0) continue;
    if (!(id in sections)) fail(`unsupported section ${id} at offset ${start}`);
    const section = new Reader(r.bytes, start, start + size);
    sections[id](section);
    if (!section.done) fail(`section ${id} is longer than what it holds, at offset ${section.at}`);
  }
  return { definitions };
}

// { definitions } of the component the bytes are.
export function parseComponent(bytes) {
  return readComponent(new Reader(bytes, 0, bytes.length));
}
