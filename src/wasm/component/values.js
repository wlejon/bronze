// The canonical ABI's values. Each type is an object that knows its size and
// alignment in memory, the core types it is passed as (`flat`), and four ways
// across: load and store (memory), lift and lower (core values).
//
// In JavaScript: an integer of 64 bits is a BigInt, a record an object, a tuple
// an array, a list of numbers a typed array and any other an array, a variant
// { tag, val }, an enum its case's name, flags an object of booleans, and an
// option the value or undefined ({ tag: 'some' | 'none', val } for an option of
// an option). A result is { tag: 'ok' | 'err', val }, or what a function
// returns or throws (instance.js).
//
// `cx` is the call's: its memory, its string encoding and its handles.

import { camel } from './names.js';

export function trap(message) {
  throw new WebAssembly.RuntimeError(message);
}

// What a function throws when its result is an error the interface declares.
export class ComponentError extends Error {
  constructor(payload) {
    super(describe(payload));
    this.payload = payload;
  }
  get name() {
    return 'ComponentError';
  }
}

function describe(payload) {
  if (payload === undefined) return 'the component answered with an error';
  if (typeof payload === 'string') return payload;
  if (payload !== null && typeof payload === 'object' && typeof payload.tag === 'string') {
    return typeof payload.val === 'string' ? `${payload.tag}: ${payload.val}` : payload.tag;
  }
  return 'the component answered with an error';
}

export const alignTo = (at, align) => Math.ceil(at / align) * align;

// ---------------------------------------------------------------- Scalars

const bits = new DataView(new ArrayBuffer(8));

const f32Bits = (value) => {
  bits.setFloat32(0, value);
  return bits.getInt32(0);
};
const f32Of = (word) => {
  bits.setInt32(0, word);
  return bits.getFloat32(0);
};
const f64Bits = (value) => {
  bits.setFloat64(0, value);
  return bits.getBigInt64(0);
};
const f64Of = (word) => {
  bits.setBigInt64(0, word);
  return bits.getFloat64(0);
};

// A character's code, which may not be a surrogate.
function charOf(code) {
  code >>>= 0;
  if (code >= 0x110000 || (code >= 0xd800 && code < 0xe000)) trap(`invalid character code ${code}`);
  return String.fromCodePoint(code);
}
function codeOf(char) {
  const text = String(char);
  const code = text.codePointAt(0);
  if (code === undefined || text.length !== (code > 0xffff ? 2 : 1) || (code >= 0xd800 && code < 0xe000)) {
    throw new TypeError(`${JSON.stringify(text)} is not one character`);
  }
  return code;
}

class Scalar {
  constructor(kind, core, size, array, read, write, fromCore, toCore) {
    this.kind = kind;
    this.flat = [core];
    this.size = size;
    this.align = size;
    this.array = array;  // the typed array of a list of these, or null
    this.read = read;
    this.write = write;
    this.fromCore = fromCore;
    this.toCore = toCore;
  }
  load(cx, at) {
    return this.read(cx.view, at);
  }
  store(cx, value, at) {
    this.write(cx.view, at, this.toCore(value));
  }
  lift(cx, flat, i) {
    return this.fromCore(flat[i]);
  }
  lower(cx, value, out) {
    out.push(this.toCore(value));
  }
}

const same = (value) => value;

export const PRIMITIVES = {
  bool: new Scalar('bool', 'i32', 1, null, (v, at) => v.getUint8(at) !== 0, (v, at, x) => v.setUint8(at, x),
    (c) => c !== 0, (x) => (x ? 1 : 0)),
  s8: new Scalar('s8', 'i32', 1, Int8Array, (v, at) => v.getInt8(at), (v, at, x) => v.setInt8(at, x),
    (c) => (c << 24) >> 24, (x) => (Number(x) << 24) >> 24),
  u8: new Scalar('u8', 'i32', 1, Uint8Array, (v, at) => v.getUint8(at), (v, at, x) => v.setUint8(at, x),
    (c) => c & 0xff, (x) => Number(x) & 0xff),
  s16: new Scalar('s16', 'i32', 2, Int16Array, (v, at) => v.getInt16(at, true), (v, at, x) => v.setInt16(at, x, true),
    (c) => (c << 16) >> 16, (x) => (Number(x) << 16) >> 16),
  u16: new Scalar('u16', 'i32', 2, Uint16Array, (v, at) => v.getUint16(at, true),
    (v, at, x) => v.setUint16(at, x, true), (c) => c & 0xffff, (x) => Number(x) & 0xffff),
  s32: new Scalar('s32', 'i32', 4, Int32Array, (v, at) => v.getInt32(at, true), (v, at, x) => v.setInt32(at, x, true),
    (c) => c | 0, (x) => Number(x) | 0),
  u32: new Scalar('u32', 'i32', 4, Uint32Array, (v, at) => v.getUint32(at, true),
    (v, at, x) => v.setUint32(at, x, true), (c) => c >>> 0, (x) => Number(x) >>> 0),
  s64: new Scalar('s64', 'i64', 8, BigInt64Array, (v, at) => v.getBigInt64(at, true),
    (v, at, x) => v.setBigInt64(at, x, true), (c) => BigInt.asIntN(64, c), (x) => BigInt.asIntN(64, BigInt(x))),
  u64: new Scalar('u64', 'i64', 8, BigUint64Array, (v, at) => v.getBigUint64(at, true),
    (v, at, x) => v.setBigUint64(at, x, true), (c) => BigInt.asUintN(64, c), (x) => BigInt.asUintN(64, BigInt(x))),
  f32: new Scalar('f32', 'f32', 4, Float32Array, (v, at) => v.getFloat32(at, true),
    (v, at, x) => v.setFloat32(at, x, true), same, (x) => Math.fround(Number(x))),
  f64: new Scalar('f64', 'f64', 8, Float64Array, (v, at) => v.getFloat64(at, true),
    (v, at, x) => v.setFloat64(at, x, true), same, Number),
  char: new Scalar('char', 'i32', 4, null, (v, at) => charOf(v.getUint32(at, true)),
    (v, at, x) => v.setUint32(at, x, true), charOf, codeOf),
};

// ---------------------------------------------------------------- Strings, lists

// What is two words, where it begins and how long it is.
class Pointed {
  constructor(kind) {
    this.kind = kind;
    this.flat = ['i32', 'i32'];
    this.size = 8;
    this.align = 4;
  }
  load(cx, at) {
    const view = cx.view;
    return this.read(cx, view.getUint32(at, true), view.getUint32(at + 4, true));
  }
  store(cx, value, at) {
    const [from, length] = this.write(cx, value);
    // Read again: what allocated may have grown the memory.
    const view = cx.view;
    view.setUint32(at, from, true);
    view.setUint32(at + 4, length, true);
  }
  lift(cx, flat, i) {
    return this.read(cx, flat[i] >>> 0, flat[i + 1] >>> 0);
  }
  lower(cx, value, out) {
    const [from, length] = this.write(cx, value);
    out.push(from, length);
  }
}

const utf8Encoder = new TextEncoder();
const utf8Decoder = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
const UTF16_TAG = 0x80000000;

function readUnits(bytes, from, count, width) {
  const parts = [];
  for (let i = 0; i < count; ) {
    const end = Math.min(count, i + 4096);
    const units = [];
    for (; i < end; i++) {
      const at = from + i * width;
      units.push(width === 1 ? bytes[at] : bytes[at] | (bytes[at + 1] << 8));
    }
    parts.push(String.fromCharCode(...units));
  }
  const text = parts.join('');
  if (width === 2 && !text.isWellFormed()) trap('a string holds half a surrogate pair');
  return text;
}

function writeUtf16(cx, text, from) {
  const view = cx.view;
  for (let i = 0; i < text.length; i++) view.setUint16(from + i * 2, text.charCodeAt(i), true);
}

class StringType extends Pointed {
  constructor() {
    super('string');
  }
  read(cx, from, length) {
    if (cx.encoding === 'utf8') {
      cx.require(from, length, 1);
      try {
        return utf8Decoder.decode(cx.bytes.subarray(from, from + length));
      } catch {
        return trap('a string is not UTF-8');
      }
    }
    let width = 2;
    if (cx.encoding === 'latin1+utf16') {
      if (length >= UTF16_TAG) length -= UTF16_TAG;
      else width = 1;
    }
    cx.require(from, length * width, 2);
    return readUnits(cx.bytes, from, length, width);
  }
  write(cx, value) {
    if (typeof value !== 'string') throw new TypeError(`expected a string, not ${typeof value}`);
    if (cx.encoding === 'utf8') {
      const bytes = utf8Encoder.encode(value);
      const from = cx.allocate(1, bytes.length);
      cx.bytes.set(bytes, from);
      return [from, bytes.length];
    }
    const text = value.toWellFormed();
    if (cx.encoding === 'latin1+utf16') {
      let latin = true;
      for (let i = 0; latin && i < text.length; i++) latin = text.charCodeAt(i) < 0x100;
      if (latin) {
        const from = cx.allocate(2, text.length);
        const bytes = cx.bytes;
        for (let i = 0; i < text.length; i++) bytes[from + i] = text.charCodeAt(i);
        return [from, text.length];
      }
    }
    const from = cx.allocate(2, text.length * 2);
    writeUtf16(cx, text, from);
    return [from, cx.encoding === 'utf16' ? text.length : text.length + UTF16_TAG];
  }
}
PRIMITIVES.string = new StringType();

export class ListType extends Pointed {
  constructor(element) {
    super('list');
    this.element = element;
  }
  read(cx, from, length) {
    const { size, align, array } = this.element;
    cx.require(from, length * size, align);
    if (array) return new array(cx.view.buffer.slice(from, from + length * size));
    const made = [];
    for (let i = 0; i < length; i++) made.push(this.element.load(cx, from + i * size));
    return made;
  }
  write(cx, value) {
    const { size, align, array } = this.element;
    if (value === null || typeof value !== 'object') throw new TypeError('expected a list');
    let list = value;
    if (list instanceof ArrayBuffer) list = new Uint8Array(list);
    if (typeof list.length !== 'number') list = Array.from(list);
    const length = list.length;
    const from = cx.allocate(align, length * size);
    if (array && (list instanceof array || (array === Uint8Array && list instanceof Uint8ClampedArray))) {
      cx.bytes.set(new Uint8Array(list.buffer, list.byteOffset, list.byteLength), from);
      return [from, length];
    }
    for (let i = 0; i < length; i++) this.element.store(cx, list[i], from + i * size);
    return [from, length];
  }
}

// ---------------------------------------------------------------- Records

// A record, or with `keys` null a tuple.
export class RecordType {
  constructor(keys, types) {
    this.kind = keys ? 'record' : 'tuple';
    this.keys = keys;
    this.types = types;
    this.flat = types.flatMap((type) => type.flat);
    this.align = types.reduce((most, type) => Math.max(most, type.align), 1);
    this.offsets = [];
    let at = 0;
    for (const type of types) {
      at = alignTo(at, type.align);
      this.offsets.push(at);
      at += type.size;
    }
    this.size = alignTo(at, this.align);
  }
  static of(fields) {
    return new RecordType(fields.map((field) => camel(field.name)), fields.map((field) => field.type));
  }
  collect(values) {
    if (!this.keys) return values;
    const made = {};
    for (let i = 0; i < values.length; i++) made[this.keys[i]] = values[i];
    return made;
  }
  member(value, i) {
    if (value === null || value === undefined) throw new TypeError(`expected a ${this.kind}, not ${value}`);
    return value[this.keys ? this.keys[i] : i];
  }
  load(cx, at) {
    return this.collect(this.types.map((type, i) => type.load(cx, at + this.offsets[i])));
  }
  store(cx, value, at) {
    for (let i = 0; i < this.types.length; i++) this.types[i].store(cx, this.member(value, i), at + this.offsets[i]);
  }
  lift(cx, flat, i) {
    return this.collect(this.types.map((type) => {
      const value = type.lift(cx, flat, i);
      i += type.flat.length;
      return value;
    }));
  }
  lower(cx, value, out) {
    for (let i = 0; i < this.types.length; i++) this.types[i].lower(cx, this.member(value, i), out);
  }
}

// ---------------------------------------------------------------- Variants

function joined(a, b) {
  if (a === b) return a;
  return a.endsWith('32') && b.endsWith('32') ? 'i32' : 'i64';
}

// A core value of a case's own type as the type that all cases share.
function widen(value, from, to) {
  if (from === to) return value;
  if (from === 'f32') value = f32Bits(value);
  else if (from === 'f64') return f64Bits(value);
  return to === 'i64' ? BigInt(value >>> 0) : value;
}
function narrow(value, from, to) {
  if (from === to) return value;
  if (to === 'f64') return f64Of(value);
  const word = from === 'i64' ? Number(BigInt.asIntN(32, value)) : value;
  return to === 'f32' ? f32Of(word) : word;
}

// Of cases [{ name, type }], the type null where a case has none. The classes
// below say how a case is told from the value in JavaScript.
export class VariantType {
  constructor(cases, kind = 'variant') {
    this.kind = kind;
    this.cases = cases;
    this.indices = new Map(cases.map((one, i) => [one.name, i]));
    this.discriminant = cases.length <= 0x100 ? 1 : cases.length <= 0x10000 ? 2 : 4;
    const types = cases.filter((one) => one.type).map((one) => one.type);
    const align = types.reduce((most, type) => Math.max(most, type.align), 1);
    this.payload = alignTo(this.discriminant, align);
    this.align = Math.max(this.discriminant, align);
    this.size = alignTo(this.payload + types.reduce((most, type) => Math.max(most, type.size), 0), this.align);
    const shared = [];
    for (const type of types) {
      type.flat.forEach((core, i) => {
        shared[i] = i < shared.length ? joined(shared[i], core) : core;
      });
    }
    this.flat = ['i32', ...shared];
  }

  // [the case's index, its payload]
  split(value) {
    const index = this.indices.get(value?.tag);
    if (index === undefined) throw new TypeError(`expected a ${this.kind}, one of ${[...this.indices.keys()].join(', ')}`);
    return [index, value.val];
  }
  make(index, payload) {
    const { name, type } = this.cases[index];
    return type ? { tag: name, val: payload } : { tag: name };
  }

  caseAt(index) {
    return this.cases[index] ?? trap(`${index} is not a case of a ${this.kind}`);
  }
  load(cx, at) {
    const view = cx.view;
    const index = this.discriminant === 1 ? view.getUint8(at)
      : this.discriminant === 2 ? view.getUint16(at, true) : view.getUint32(at, true);
    const { type } = this.caseAt(index);
    return this.make(index, type ? type.load(cx, at + this.payload) : undefined);
  }
  store(cx, value, at) {
    const [index, payload] = this.split(value);
    const view = cx.view;
    if (this.discriminant === 1) view.setUint8(at, index);
    else if (this.discriminant === 2) view.setUint16(at, index, true);
    else view.setUint32(at, index, true);
    this.cases[index].type?.store(cx, payload, at + this.payload);
  }
  lift(cx, flat, i) {
    const index = flat[i] >>> 0;
    const { type } = this.caseAt(index);
    if (!type) return this.make(index, undefined);
    const own = type.flat.map((core, j) => narrow(flat[i + 1 + j], this.flat[1 + j], core));
    return this.make(index, type.lift(cx, own, 0));
  }
  lower(cx, value, out) {
    const [index, payload] = this.split(value);
    out.push(index);
    const { type } = this.cases[index];
    const own = [];
    type?.lower(cx, payload, own);
    for (let j = 1; j < this.flat.length; j++) {
      const to = this.flat[j];
      if (j <= own.length) out.push(widen(own[j - 1], type.flat[j - 1], to));
      else out.push(to === 'i64' ? 0n : 0);
    }
  }
}

export class EnumType extends VariantType {
  constructor(names) {
    super(names.map((name) => ({ name, type: null })), 'enum');
  }
  split(value) {
    const index = this.indices.get(value);
    if (index === undefined) {
      throw new TypeError(`expected one of ${[...this.indices.keys()].join(', ')}, not ${String(value)}`);
    }
    return [index, undefined];
  }
  make(index) {
    return this.cases[index].name;
  }
}

export class OptionType extends VariantType {
  constructor(type) {
    super([{ name: 'none', type: null }, { name: 'some', type }], 'option');
    this.tagged = type.kind === 'option';
  }
  split(value) {
    if (this.tagged) return super.split(value);
    return value === undefined || value === null ? [0, undefined] : [1, value];
  }
  make(index, payload) {
    return this.tagged ? super.make(index, payload) : payload;
  }
}

export class ResultType extends VariantType {
  constructor(ok, err) {
    super([{ name: 'ok', type: ok }, { name: 'err', type: err }], 'result');
  }
}

// ---------------------------------------------------------------- Flags

export class FlagsType {
  constructor(names) {
    this.kind = 'flags';
    this.keys = names.map(camel);
    const count = names.length;
    this.words = Math.ceil(count / 32);
    this.align = count <= 8 ? 1 : count <= 16 ? 2 : 4;
    this.size = this.align < 4 ? this.align : this.words * 4;
    this.flat = Array(this.words).fill('i32');
  }
  unpack(words) {
    const made = {};
    this.keys.forEach((key, i) => (made[key] = ((words[i >> 5] >>> (i & 31)) & 1) === 1));
    return made;
  }
  pack(value) {
    const words = Array(this.words).fill(0);
    if (value === undefined || value === null) return words;
    if (typeof value !== 'object') throw new TypeError('expected an object of flags');
    this.keys.forEach((key, i) => {
      if (value[key]) words[i >> 5] |= 1 << (i & 31);
    });
    return words;
  }
  load(cx, at) {
    const view = cx.view;
    if (this.align === 1) return this.unpack([view.getUint8(at)]);
    if (this.align === 2) return this.unpack([view.getUint16(at, true)]);
    return this.unpack(this.flat.map((core, i) => view.getInt32(at + i * 4, true)));
  }
  store(cx, value, at) {
    const words = this.pack(value);
    const view = cx.view;
    if (this.align === 1) view.setUint8(at, words[0]);
    else if (this.align === 2) view.setUint16(at, words[0], true);
    else words.forEach((word, i) => view.setInt32(at + i * 4, word, true));
  }
  lift(cx, flat, i) {
    return this.unpack(flat.slice(i, i + this.words));
  }
  lower(cx, value, out) {
    out.push(...this.pack(value));
  }
}

// ---------------------------------------------------------------- Handles

// `own` or `borrow` of a resource: a number in the instance's table.
export class HandleType {
  constructor(kind, resource) {
    this.kind = kind;
    this.resource = resource;
    this.flat = ['i32'];
    this.size = 4;
    this.align = 4;
  }
  fromHandle(cx, handle) {
    return this.kind === 'own' ? cx.liftOwn(handle, this.resource) : cx.liftBorrow(handle, this.resource);
  }
  toHandle(cx, value) {
    return this.kind === 'own' ? cx.lowerOwn(value, this.resource) : cx.lowerBorrow(value, this.resource);
  }
  load(cx, at) {
    return this.fromHandle(cx, cx.view.getUint32(at, true));
  }
  store(cx, value, at) {
    cx.view.setInt32(at, this.toHandle(cx, value), true);
  }
  lift(cx, flat, i) {
    return this.fromHandle(cx, flat[i] >>> 0);
  }
  lower(cx, value, out) {
    out.push(this.toHandle(cx, value));
  }
}
