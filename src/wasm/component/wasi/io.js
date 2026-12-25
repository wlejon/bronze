// wasi:io: errors, what can be waited for, and streams of bytes.

import { DISPOSE } from '../resources.js';

const NEVER = 0xffffffffffffffffn;
const MOST = 0x10000;

// wasi:io/error's resource. `code` is wasi:filesystem's name for it, if that
// is where it came from.
export class IoError {
  constructor(message, code = undefined) {
    this.message = message;
    this.code = code;
  }
  toDebugString() {
    return this.message;
  }
}

const closed = () => ({ tag: 'closed' });
const broken = (error) => ({
  tag: 'last-operation-failed',
  val: typeof error === 'string' ? new IoError(error, error) : new IoError(String(error?.message ?? error)),
});

// ---------------------------------------------------------------- Waiting

// Something to wait for: `ready()` says whether it has come, and it comes at a
// time (`at`, in nanoseconds of the monotonic clock) or when a promise from
// `wait()` settles.
export class Pollable {
  constructor(io, { ready, at = NEVER, wait = null }) {
    this.io = io;
    this.isReady = ready;
    this.at = at;
    this.wait = wait;
  }
  ready() {
    return this.isReady();
  }
  block() {
    const waited = this.io.poll([this]);
    return waited instanceof Promise ? waited.then(() => undefined) : undefined;
  }
}

export class Io {
  // With `suspends` a wait gives its thread back, by a promise; without it the
  // thread sleeps, and only a time can be waited for.
  constructor(system, suspends) {
    this.system = system;
    this.suspends = suspends;
    this.always = new Pollable(this, { ready: () => true });
  }

  at(instant) {
    return new Pollable(this, { ready: () => this.system.now(1) >= instant, at: instant });
  }

  // The places in the list of those that are ready, after waiting for one.
  poll(list) {
    if (list.length === 0) throw new WebAssembly.RuntimeError('wasi:io/poll: there is nothing to wait for');
    const ready = [];
    list.forEach((one, i) => {
      if (one.isReady()) ready.push(i);
    });
    if (ready.length !== 0) return Uint32Array.from(ready);

    const first = list.reduce((least, one) => (one.at < least ? one.at : least), NEVER);
    const now = this.system.now(1);
    const left = first > now ? first - now : 0n;
    if (!this.suspends) {
      if (first === NEVER) throw new Error('waiting for this needs a component instantiated with { suspends: true }');
      this.system.sleep(left);
      return this.poll(list);
    }
    const waits = list.filter((one) => one.wait).map((one) => one.wait());
    let timer;
    if (first !== NEVER) {
      // A timer counts milliseconds, and no more than 2^31 of them.
      const milliseconds = Math.min(Math.ceil(Number(left) / 1e6), 0x7fffffff);
      waits.push(new Promise((resolve) => {
        timer = setTimeout(resolve, milliseconds);
      }));
    }
    const again = () => {
      if (timer !== undefined) clearTimeout(timer);
      return this.poll(list);
    };
    return Promise.race(waits).then(again, again);
  }
}

// ---------------------------------------------------------------- Streams

const amount = (length) => (length > BigInt(MOST) ? MOST : Number(length));

// Reads from a `source`: `take(count)` answers bytes, null when there are none
// yet, and undefined at the end; `wait()`, if it can answer null, is a promise
// for there being more to take.
export class InputStream {
  constructor(io, source) {
    this.io = io;
    this.source = source;
    this.ended = false;
  }
  read(length) {
    if (this.ended) throw closed();
    if (length === 0n) return new Uint8Array(0);
    let got;
    try {
      got = this.source.take(amount(length));
    } catch (error) {
      this.ended = true;
      throw broken(error);
    }
    if (got === undefined) {
      this.ended = true;
      throw closed();
    }
    return got ?? new Uint8Array(0);
  }
  blockingRead(length) {
    const got = this.read(length);
    if (got.length !== 0 || length === 0n) return got;
    const waited = this.subscribe().block();
    return waited ? waited.then(() => this.blockingRead(length)) : this.blockingRead(length);
  }
  skip(length) {
    return BigInt(this.read(length).length);
  }
  blockingSkip(length) {
    const got = this.blockingRead(length);
    return got instanceof Promise ? got.then((bytes) => BigInt(bytes.length)) : BigInt(got.length);
  }
  subscribe() {
    const { source } = this;
    if (!source.wait) return this.io.always;
    return new Pollable(this.io, { ready: () => this.ended || source.ready(), wait: () => source.wait() });
  }
  [DISPOSE]() {
    this.source.close?.();
  }
}

// Writes to a `sink`, whose `write(bytes)` takes them all.
export class OutputStream {
  constructor(io, sink) {
    this.io = io;
    this.sink = sink;
    this.ended = false;
  }
  checkWrite() {
    if (this.ended) throw closed();
    return BigInt(MOST);
  }
  write(bytes) {
    if (this.ended) throw closed();
    try {
      this.sink.write(bytes);
    } catch (error) {
      this.ended = true;
      throw broken(error);
    }
  }
  flush() {
    if (this.ended) throw closed();
  }
  blockingFlush() {
    this.flush();
  }
  blockingWriteAndFlush(bytes) {
    this.write(bytes);
  }
  writeZeroes(length) {
    this.write(new Uint8Array(amount(length)));
  }
  blockingWriteZeroesAndFlush(length) {
    this.writeZeroes(length);
  }
  splice(from, length) {
    const bytes = from.read(length);
    this.write(bytes);
    return BigInt(bytes.length);
  }
  blockingSplice(from, length) {
    const write = (bytes) => {
      this.write(bytes);
      return BigInt(bytes.length);
    };
    const got = from.blockingRead(length);
    return got instanceof Promise ? got.then(write) : write(got);
  }
  subscribe() {
    return this.io.always;
  }
  [DISPOSE]() {
    this.sink.close?.();
  }
}

export function ioInterfaces(io) {
  return {
    'wasi:io/error': { Error: IoError },
    'wasi:io/poll': { Pollable, poll: (list) => io.poll(list) },
    'wasi:io/streams': { InputStream, OutputStream },
  };
}
