// The machine as WASI preview 2 needs it, by way of a preview 1 `WASI` object
// (bronze's, or node:wasi's): its files, clocks, random bytes and standard
// streams, and with them its walls around the folders it was given. The
// functions work on a memory of their own; an error is thrown as preview 2's
// name for it.

const ERRORS = {
  2: 'access', 6: 'would-block', 7: 'already', 8: 'bad-descriptor', 10: 'busy', 16: 'deadlock', 19: 'quota',
  20: 'exist', 22: 'file-too-large', 25: 'illegal-byte-sequence', 26: 'in-progress', 27: 'interrupted',
  28: 'invalid', 29: 'io', 31: 'is-directory', 32: 'loop', 34: 'too-many-links', 35: 'message-size',
  37: 'name-too-long', 43: 'no-device', 44: 'no-entry', 46: 'no-lock', 48: 'insufficient-memory',
  51: 'insufficient-space', 54: 'not-directory', 55: 'not-empty', 56: 'not-recoverable', 58: 'unsupported',
  59: 'no-tty', 60: 'no-such-device', 61: 'overflow', 63: 'not-permitted', 64: 'pipe', 69: 'read-only',
  70: 'invalid-seek', 74: 'text-file-busy', 75: 'cross-device', 76: 'not-permitted',
};
export const TYPES = [
  'unknown', 'block-device', 'character-device', 'directory', 'regular-file', 'socket', 'socket', 'symbolic-link',
];

// The memory: what functions answer with, their structures, then two halves
// for names and bytes.
const RESULT = 0;
const STRUCT = 64;
const DATA = 0x10000;
const HALF = 0x18000;
const PAGES = 4;
export const MOST_BYTES = 2 * HALF;

const encoder = new TextEncoder();
const decoder = new TextDecoder();

function check(errno) {
  if (errno !== 0) throw ERRORS[errno] ?? 'io';
}

export class Preview1 {
  constructor({ WASI, preopens = {} }) {
    const wasi = new WASI({ version: 'preview1', args: [], env: {}, preopens, returnOnExit: true });
    this.memory = new WebAssembly.Memory({ initial: PAGES });
    wasi.initialize({ exports: { memory: this.memory } });
    this.system = wasi.wasiImport;
    this.bytes = new Uint8Array(this.memory.buffer);
    this.view = new DataView(this.memory.buffer);
  }

  word(at = RESULT) {
    return this.view.getUint32(at, true);
  }
  long(at = RESULT) {
    return this.view.getBigUint64(at, true);
  }
  // Puts a name in the first or second half; [address, size].
  name(text, half = 0) {
    const bytes = encoder.encode(text);
    if (bytes.length > HALF) throw 'name-too-long';
    const at = DATA + half * HALF;
    this.bytes.set(bytes, at);
    return [at, bytes.length];
  }

  // ------------------------------------------------------------ Clocks, random

  // Nanoseconds; clock 0 is the time of day, 1 only goes forward.
  now(clock) {
    check(this.system.clock_time_get(clock, 0n, RESULT));
    return this.long();
  }
  resolution(clock) {
    check(this.system.clock_res_get(clock, RESULT));
    return this.long();
  }
  sleep(nanoseconds) {
    this.bytes.fill(0, STRUCT, STRUCT + 48);
    this.view.setUint32(STRUCT + 16, 1, true);
    this.view.setBigUint64(STRUCT + 24, nanoseconds, true);
    check(this.system.poll_oneoff(STRUCT, STRUCT + 64, 1, RESULT));
  }
  random(count) {
    const made = new Uint8Array(count);
    for (let at = 0; at < count; at += MOST_BYTES) {
      const size = Math.min(MOST_BYTES, count - at);
      check(this.system.random_get(DATA, size));
      made.set(this.bytes.subarray(DATA, DATA + size), at);
    }
    return made;
  }
  // Leaves the program by a throw it cannot catch.
  exit(code) {
    this.system.proc_exit(code);
  }

  // ------------------------------------------------------------ Descriptors

  // [[descriptor, name]] of the folders given.
  preopens() {
    const found = [];
    for (let fd = 3; ; fd++) {
      if (this.system.fd_prestat_get(fd, RESULT) !== 0) return found;
      const size = this.word(RESULT + 4);
      check(this.system.fd_prestat_dir_name(fd, DATA, size));
      found.push([fd, decoder.decode(this.bytes.subarray(DATA, DATA + size))]);
    }
  }
  close(fd) {
    this.system.fd_close(fd);
  }
  // At most `count` bytes, from `offset` or from where the last read ended.
  read(fd, count, offset = null) {
    this.view.setUint32(STRUCT, DATA, true);
    this.view.setUint32(STRUCT + 4, Math.min(count, MOST_BYTES), true);
    check(offset === null
      ? this.system.fd_read(fd, STRUCT, 1, RESULT)
      : this.system.fd_pread(fd, STRUCT, 1, offset, RESULT));
    return this.bytes.slice(DATA, DATA + this.word());
  }
  // Writes them all.
  write(fd, bytes, offset = null) {
    for (let at = 0; at < bytes.length; ) {
      const part = bytes.subarray(at, at + MOST_BYTES);
      this.bytes.set(part, DATA);
      this.view.setUint32(STRUCT, DATA, true);
      this.view.setUint32(STRUCT + 4, part.length, true);
      check(offset === null
        ? this.system.fd_write(fd, STRUCT, 1, RESULT)
        : this.system.fd_pwrite(fd, STRUCT, 1, offset + BigInt(at), RESULT));
      const written = this.word();
      if (written === 0) throw 'io';
      at += written;
    }
  }
  advise(fd, offset, length, advice) {
    check(this.system.fd_advise(fd, offset, length, advice));
  }
  sync(fd, dataOnly) {
    check(dataOnly ? this.system.fd_datasync(fd) : this.system.fd_sync(fd));
  }
  setSize(fd, size) {
    check(this.system.fd_filestat_set_size(fd, size));
  }
  type(fd) {
    check(this.system.fd_fdstat_get(fd, STRUCT));
    return this.bytes[STRUCT];
  }

  info() {
    const at = STRUCT;
    return {
      device: this.long(at),
      inode: this.long(at + 8),
      type: this.bytes[at + 16],
      links: this.long(at + 24),
      size: this.long(at + 32),
      accessed: this.long(at + 40),
      modified: this.long(at + 48),
      changed: this.long(at + 56),
    };
  }
  stat(fd) {
    check(this.system.fd_filestat_get(fd, STRUCT));
    return this.info();
  }
  statAt(fd, follow, path) {
    check(this.system.path_filestat_get(fd, follow, ...this.name(path), STRUCT));
    return this.info();
  }
  // `which` says of each time whether it is given, now, or left as it is.
  setTimes(fd, accessed, modified, which) {
    check(this.system.fd_filestat_set_times(fd, accessed, modified, which));
  }
  setTimesAt(fd, follow, path, accessed, modified, which) {
    check(this.system.path_filestat_set_times(fd, follow, ...this.name(path), accessed, modified, which));
  }

  // [{ name, type }], without "." and "..".
  list(fd) {
    const found = [];
    for (let cookie = 0n; ; ) {
      check(this.system.fd_readdir(fd, DATA, MOST_BYTES, cookie, RESULT));
      const used = this.word();
      const end = DATA + used;
      let at = DATA;
      while (at + 24 <= end) {
        const size = this.word(at + 16);
        // The last one of a full buffer is cut: it is asked for again.
        if (at + 24 + size > end) break;
        const name = decoder.decode(this.bytes.subarray(at + 24, at + 24 + size));
        if (name !== '.' && name !== '..') found.push({ name, type: this.bytes[at + 20] });
        cookie = this.long(at);
        at += 24 + size;
      }
      if (used < MOST_BYTES || at === DATA) return found;
    }
  }

  // ------------------------------------------------------------ Paths

  open(fd, follow, path, how, rights, inheriting, flags) {
    check(this.system.path_open(fd, follow, ...this.name(path), how, rights, inheriting, flags, RESULT));
    return this.word();
  }
  createDirectory(fd, path) {
    check(this.system.path_create_directory(fd, ...this.name(path)));
  }
  removeDirectory(fd, path) {
    check(this.system.path_remove_directory(fd, ...this.name(path)));
  }
  unlink(fd, path) {
    check(this.system.path_unlink_file(fd, ...this.name(path)));
  }
  rename(fd, path, toFd, toPath) {
    check(this.system.path_rename(fd, ...this.name(path), toFd, ...this.name(toPath, 1)));
  }
  link(fd, follow, path, toFd, toPath) {
    check(this.system.path_link(fd, follow, ...this.name(path), toFd, ...this.name(toPath, 1)));
  }
  symlink(target, fd, path) {
    check(this.system.path_symlink(...this.name(target), fd, ...this.name(path, 1)));
  }
  readlink(fd, path) {
    const at = DATA + HALF;
    check(this.system.path_readlink(fd, ...this.name(path), at, HALF, RESULT));
    return decoder.decode(this.bytes.subarray(at, at + this.word()));
  }
}
