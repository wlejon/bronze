// wasi:filesystem, over the descriptors of preview 1.

import { DISPOSE } from '../resources.js';
import { InputStream, IoError, OutputStream } from './io.js';
import { MOST_BYTES, TYPES } from './preview1.js';

// The rights of preview 1 that go with each of preview 2's flags: those of a
// file and a folder that is read, and of one that is written.
const bitsOf = (...bits) => bits.reduce((made, bit) => made | (1n << BigInt(bit)), 0n);
const READING = bitsOf(0, 1, 2, 3, 4, 5, 7, 14, 21, 23, 27);
const WRITING = bitsOf(0, 2, 3, 4, 5, 6, 7, 8, 21, 22, 23, 27);
const FOLDER = bitsOf(9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 24, 25, 26);

const HOW = { create: 1, directory: 2, exclusive: 4, truncate: 8 };
const FLAGS = { dataIntegritySync: 2, requestedWriteSync: 8, fileIntegritySync: 16 };
const ADVICE = ['normal', 'sequential', 'random', 'will-need', 'dont-need', 'no-reuse'];

const bitsFrom = (names, given) =>
  Object.keys(names).reduce((made, name) => (given[name] ? made | names[name] : made), 0);
const follow = (pathFlags) => (pathFlags.symlinkFollow ? 1 : 0);

const BILLION = 1000000000n;
const dateTime = (nanoseconds) => ({
  seconds: nanoseconds / BILLION,
  nanoseconds: Number(nanoseconds % BILLION),
});

// The two times and the flags that say what is done with each.
function newTimes(accessed, modified) {
  let which = 0;
  const times = [accessed, modified].map((time, i) => {
    if (time.tag === 'no-change') return 0n;
    which |= (time.tag === 'now' ? 2 : 1) << (i * 2);
    return time.tag === 'now' ? 0n : time.val.seconds * BILLION + BigInt(time.val.nanoseconds);
  });
  return [...times, which];
}

const statOf = (info) => ({
  type: TYPES[info.type] ?? 'unknown',
  linkCount: info.links,
  size: info.size,
  dataAccessTimestamp: dateTime(info.accessed),
  dataModificationTimestamp: dateTime(info.modified),
  statusChangeTimestamp: dateTime(info.changed),
});
const hashOf = (info) => ({ lower: info.inode, upper: info.device });

class DirectoryEntryStream {
  constructor(entries) {
    this.entries = entries;
    this.next = 0;
  }
  readDirectoryEntry() {
    const entry = this.entries[this.next++];
    return entry && { type: TYPES[entry.type] ?? 'unknown', name: entry.name };
  }
}

// An open file or folder. Its streams use the same descriptor, which is closed
// with the last of them.
class Descriptor {
  constructor(io, fd, flags) {
    this.io = io;
    this.system = io.system;
    this.fd = fd;
    this.flags = flags;
    this.users = 1;
  }
  [DISPOSE]() {
    if (--this.users === 0) this.system.close(this.fd);
  }
  stream(made) {
    this.users++;
    let open = true;
    made.close = () => {
      if (open) this[DISPOSE]();
      open = false;
    };
    return made;
  }

  readViaStream(offset) {
    return new InputStream(this.io, this.stream({
      take: (count) => {
        const bytes = this.system.read(this.fd, count, offset);
        offset += BigInt(bytes.length);
        return bytes.length === 0 ? undefined : bytes;
      },
    }));
  }
  writeViaStream(offset) {
    return new OutputStream(this.io, this.stream({
      write: (bytes) => {
        this.system.write(this.fd, bytes, offset);
        offset += BigInt(bytes.length);
      },
    }));
  }
  appendViaStream() {
    return new OutputStream(this.io, this.stream({
      write: (bytes) => this.system.write(this.fd, bytes, this.system.stat(this.fd).size),
    }));
  }
  read(length, offset) {
    const wanted = length > BigInt(MOST_BYTES) ? MOST_BYTES : Number(length);
    const bytes = this.system.read(this.fd, wanted, offset);
    return [bytes, bytes.length < wanted];
  }
  write(bytes, offset) {
    this.system.write(this.fd, bytes, offset);
    return BigInt(bytes.length);
  }

  advise(offset, length, advice) {
    this.system.advise(this.fd, offset, length, ADVICE.indexOf(advice));
  }
  syncData() {
    this.system.sync(this.fd, true);
  }
  sync() {
    this.system.sync(this.fd, false);
  }
  getFlags() {
    return this.flags;
  }
  getType() {
    return TYPES[this.system.stat(this.fd).type] ?? 'unknown';
  }
  setSize(size) {
    this.system.setSize(this.fd, size);
  }
  setTimes(accessed, modified) {
    this.system.setTimes(this.fd, ...newTimes(accessed, modified));
  }
  stat() {
    return statOf(this.system.stat(this.fd));
  }
  isSameObject(other) {
    const mine = this.system.stat(this.fd);
    const its = this.system.stat(other.fd);
    return mine.device === its.device && mine.inode === its.inode;
  }
  metadataHash() {
    return hashOf(this.system.stat(this.fd));
  }

  readDirectory() {
    return new DirectoryEntryStream(this.system.list(this.fd));
  }
  statAt(pathFlags, path) {
    return statOf(this.system.statAt(this.fd, follow(pathFlags), path));
  }
  metadataHashAt(pathFlags, path) {
    return hashOf(this.system.statAt(this.fd, follow(pathFlags), path));
  }
  setTimesAt(pathFlags, path, accessed, modified) {
    this.system.setTimesAt(this.fd, follow(pathFlags), path, ...newTimes(accessed, modified));
  }
  openAt(pathFlags, path, openFlags, flags) {
    const how = bitsFrom(HOW, openFlags);
    let rights = flags.write ? WRITING : READING;
    if (flags.read) rights |= READING;
    if (openFlags.directory) rights = READING | FOLDER;
    const fd = this.system.open(
      this.fd, follow(pathFlags), path, how, rights, READING | WRITING | FOLDER, bitsFrom(FLAGS, flags));
    return new Descriptor(this.io, fd, flags);
  }
  createDirectoryAt(path) {
    this.system.createDirectory(this.fd, path);
  }
  removeDirectoryAt(path) {
    this.system.removeDirectory(this.fd, path);
  }
  unlinkFileAt(path) {
    this.system.unlink(this.fd, path);
  }
  renameAt(path, folder, newPath) {
    this.system.rename(this.fd, path, folder.fd, newPath);
  }
  linkAt(pathFlags, path, folder, newPath) {
    this.system.link(this.fd, follow(pathFlags), path, folder.fd, newPath);
  }
  symlinkAt(target, path) {
    this.system.symlink(target, this.fd, path);
  }
  readlinkAt(path) {
    return this.system.readlink(this.fd, path);
  }
}

export function filesystemInterfaces(io) {
  const folders = io.system.preopens();
  return {
    'wasi:filesystem/types': {
      Descriptor,
      DirectoryEntryStream,
      filesystemErrorCode: (error) => (error instanceof IoError ? error.code : undefined),
    },
    'wasi:filesystem/preopens': {
      Descriptor,
      getDirectories: () => folders.map(([fd, name]) => {
        const made = new Descriptor(io, fd, { read: true, mutateDirectory: true });
        // The program may ask again: the folder stays open.
        made.users++;
        return [made, name];
      }),
    },
  };
}
