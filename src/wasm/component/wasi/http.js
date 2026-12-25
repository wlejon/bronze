// wasi:http's client, by way of a `fetch` function. A request is sent whole,
// when its body is finished; a response's body is read as it comes. Without a
// fetch every request is refused.

import { DISPOSE } from '../resources.js';
import { InputStream, OutputStream, Pollable } from './io.js';

const METHODS = ['get', 'head', 'post', 'put', 'delete', 'connect', 'options', 'trace', 'patch'];
const decoder = new TextDecoder();
const encoder = new TextEncoder();

const TOKEN = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;
// The connection's own, which are not a program's to set.
const FORBIDDEN = new Set(['connection', 'keep-alive', 'proxy-connection', 'transfer-encoding', 'upgrade', 'host',
  'http2-settings']);

class Fields {
  constructor() {
    this.list = [];  // [name, bytes]
    this.fixed = false;
  }
  static fromList(entries) {
    const made = new Fields();
    for (const [name, value] of entries) made.append(name, value);
    return made;
  }
  // A copy that may not be changed.
  static fixedOf(list) {
    const made = new Fields();
    made.list = list.slice();
    made.fixed = true;
    return made;
  }
  changing(name, values = []) {
    if (this.fixed) throw { tag: 'immutable' };
    if (!TOKEN.test(name) || values.some((value) => value.some((byte) => byte === 0 || byte === 10 || byte === 13))) {
      throw { tag: 'invalid-syntax' };
    }
    if (FORBIDDEN.has(name.toLowerCase())) throw { tag: 'forbidden' };
  }
  static same(name) {
    const wanted = name.toLowerCase();
    return ([own]) => own.toLowerCase() === wanted;
  }
  get(name) {
    return this.list.filter(Fields.same(name)).map(([, value]) => value);
  }
  has(name) {
    return this.list.some(Fields.same(name));
  }
  set(name, values) {
    this.changing(name, values);
    this.delete(name);
    for (const value of values) this.list.push([name, value]);
  }
  delete(name) {
    this.changing(name);
    const same = Fields.same(name);
    this.list = this.list.filter((entry) => !same(entry));
  }
  append(name, value) {
    this.changing(name, [value]);
    this.list.push([name, value]);
  }
  entries() {
    return this.list.slice();
  }
  clone() {
    const made = new Fields();
    made.list = this.list.slice();
    return made;
  }
}

// ---------------------------------------------------------------- Requests

class OutgoingBody {
  constructor(io) {
    this.io = io;
    this.parts = [];
    this.taken = false;
    this.finished = new Promise((resolve) => {
      this.end = resolve;
    });
  }
  write() {
    if (this.taken) throw undefined;
    this.taken = true;
    return new OutputStream(this.io, { write: (bytes) => void this.parts.push(bytes) });
  }
  static finish(body) {
    body.end(true);
  }
  // Dropped without having been finished, it is not a whole one.
  [DISPOSE]() {
    this.end(false);
  }
  bytes() {
    const made = new Uint8Array(this.parts.reduce((size, part) => size + part.length, 0));
    let at = 0;
    for (const part of this.parts) {
      made.set(part, at);
      at += part.length;
    }
    return made;
  }
}

class RequestOptions {
  connectTimeout() {
    return this.connect;
  }
  setConnectTimeout(duration) {
    this.connect = duration;
  }
  firstByteTimeout() {
    return this.firstByte;
  }
  setFirstByteTimeout(duration) {
    this.firstByte = duration;
  }
  betweenBytesTimeout() {
    return this.betweenBytes;
  }
  setBetweenBytesTimeout(duration) {
    this.betweenBytes = duration;
  }
}

function outgoingRequestClass(io) {
  return class OutgoingRequest {
    constructor(headers) {
      this.fields = Fields.fixedOf(headers.list);
      this.verb = { tag: 'get' };
      this.path = undefined;
      this.protocol = undefined;
      this.host = undefined;
      this.content = null;
    }
    body() {
      if (this.content) throw undefined;
      this.content = new OutgoingBody(io);
      return this.content;
    }
    method() {
      return this.verb;
    }
    setMethod(method) {
      if (method.tag === 'other' && !TOKEN.test(method.val)) throw undefined;
      this.verb = method;
    }
    pathWithQuery() {
      return this.path;
    }
    setPathWithQuery(path) {
      if (path !== undefined && /[\s#]/.test(path)) throw undefined;
      this.path = path;
    }
    scheme() {
      return this.protocol;
    }
    setScheme(scheme) {
      this.protocol = scheme;
    }
    authority() {
      return this.host;
    }
    setAuthority(authority) {
      if (authority !== undefined && /[\s/?#]/.test(authority)) throw undefined;
      this.host = authority;
    }
    headers() {
      return this.fields;
    }
    url() {
      const scheme = this.protocol;
      const name = !scheme ? 'https' : scheme.tag === 'other' ? scheme.val : scheme.tag.toLowerCase();
      if (name !== 'http' && name !== 'https') throw { tag: 'HTTP-protocol-error' };
      if (!this.host) throw { tag: 'HTTP-request-URI-invalid' };
      const path = this.path || '/';
      return `${name}://${this.host}${path[0] === '/' ? '' : '/'}${path}`;
    }
    verbName() {
      return METHODS.includes(this.verb.tag) ? this.verb.tag.toUpperCase() : this.verb.val;
    }
  };
}

// ---------------------------------------------------------------- Responses

// The bytes of a response as they come, for an InputStream.
class BodySource {
  constructor(response) {
    this.reader = response.body?.getReader?.() ?? null;
    this.response = this.reader ? null : response;
    this.held = null;
    this.over = false;
    this.error = null;
    this.reading = null;
  }
  ready() {
    return this.held !== null || this.over;
  }
  take(count) {
    if (this.held === null) {
      if (this.error) throw this.error;
      if (this.over) return undefined;
      this.wait();
      return null;
    }
    const got = this.held.subarray(0, count);
    this.held = got.length === this.held.length ? null : this.held.subarray(count);
    return got;
  }
  wait() {
    if (this.ready()) return Promise.resolve();
    this.reading ??= this.next().then((bytes) => {
      if (bytes === null) this.over = true;
      else if (bytes.length !== 0) this.held = bytes;
    }, (error) => {
      this.error = error;
      this.over = true;
    }).finally(() => {
      this.reading = null;
    });
    return this.reading;
  }
  async next() {
    if (this.reader) {
      const { done, value } = await this.reader.read();
      return done ? null : value;
    }
    if (!this.response) return null;
    const whole = new Uint8Array(await this.response.arrayBuffer());
    this.response = null;
    return whole;
  }
  close() {
    if (this.over) return;
    this.over = true;
    this.reader?.cancel().catch(() => {});
  }
}

class FutureTrailers {
  constructor(io) {
    this.io = io;
    this.given = false;
  }
  subscribe() {
    return this.io.always;
  }
  get() {
    if (this.given) return { tag: 'err' };
    this.given = true;
    return { tag: 'ok', val: { tag: 'ok', val: undefined } };
  }
}

class IncomingBody {
  constructor(io, response) {
    this.io = io;
    this.source = new BodySource(response);
    this.taken = false;
  }
  stream() {
    if (this.taken) throw undefined;
    this.taken = true;
    return new InputStream(this.io, this.source);
  }
  static finish(body) {
    body.source.close();
    return new FutureTrailers(body.io);
  }
  [DISPOSE]() {
    this.source.close();
  }
}

class IncomingResponse {
  constructor(io, response) {
    this.io = io;
    this.response = response;
    this.taken = false;
    this.fields = Fields.fixedOf(Array.from(response.headers, ([name, value]) => [name, encoder.encode(value)]));
  }
  status() {
    return this.response.status;
  }
  headers() {
    return this.fields;
  }
  consume() {
    if (this.taken) throw undefined;
    this.taken = true;
    return new IncomingBody(this.io, this.response);
  }
}

class FutureIncomingResponse {
  constructor(io, sent) {
    this.io = io;
    this.answer = undefined;
    this.given = false;
    this.settled = sent.then(
      (response) => {
        this.answer = { tag: 'ok', val: new IncomingResponse(io, response) };
      },
      (error) => {
        this.answer = { tag: 'err', val: typeof error?.tag === 'string' ? error : errorCode(error) };
      },
    );
  }
  subscribe() {
    return new Pollable(this.io, { ready: () => this.answer !== undefined, wait: () => this.settled });
  }
  get() {
    if (this.answer === undefined) return undefined;
    if (this.given) return { tag: 'err' };
    this.given = true;
    return { tag: 'ok', val: this.answer };
  }
}

function errorCode(error) {
  if (error?.name === 'AbortError' || error?.name === 'TimeoutError') return { tag: 'HTTP-response-timeout' };
  const cause = error?.cause;
  return { tag: 'internal-error', val: String(cause?.message ?? error?.message ?? error) };
}

async function send(fetch, request, options) {
  const url = request.url();
  const method = request.verbName();
  const headers = request.fields.list.map(([name, value]) => [name, decoder.decode(value)]);
  const init = { method, headers, redirect: 'manual' };
  if (request.content) {
    if (!(await request.content.finished)) throw { tag: 'internal-error', val: 'the request was not finished' };
    const body = request.content.bytes();
    if (body.length !== 0) init.body = body;
  }
  const limit = options?.firstByte;
  if (limit === undefined) return fetch(url, init);
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), Number(limit) / 1e6);
  try {
    return await fetch(url, { ...init, signal: controller.signal });
  } finally {
    clearTimeout(timer);
  }
}

// The resources of a server, which nothing here makes any of.
class IncomingRequest {}
class ResponseOutparam {
  static set() {
    throw new Error('wasi:http: there is no request to respond to');
  }
}
class OutgoingResponse {
  constructor() {
    throw new Error('wasi:http: there is no request to respond to');
  }
}

export function httpInterfaces(io, fetch) {
  const OutgoingRequest = outgoingRequestClass(io);
  return {
    'wasi:http/types': {
      Fields,
      FutureIncomingResponse,
      FutureTrailers,
      IncomingBody,
      IncomingRequest,
      IncomingResponse,
      OutgoingBody,
      OutgoingRequest,
      OutgoingResponse,
      RequestOptions,
      ResponseOutparam,
      httpErrorCode: () => undefined,
    },
    'wasi:http/outgoing-handler': {
      FutureIncomingResponse,
      OutgoingRequest,
      RequestOptions,
      handle: (request, options) => {
        if (!fetch || !io.suspends) throw { tag: 'HTTP-request-denied' };
        return new FutureIncomingResponse(io, send(fetch, request, options));
      },
    },
  };
}
