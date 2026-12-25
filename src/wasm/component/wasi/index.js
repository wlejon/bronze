// WASI preview 2 for a component's imports, and the running of a command.
//
//   const system = wasi({ WASI, args: ['prog'], preopens: { '/data': './data' } });
//   const { exports } = await instantiate(bytes, system.imports);
//
// `WASI` is the class of node:wasi, which is how the machine is reached. There
// are no sockets: every one asked for is refused.

import { instantiate } from '../index.js';
import { findExport } from '../names.js';
import { ComponentError } from '../values.js';
import { filesystemInterfaces } from './filesystem.js';
import { httpInterfaces } from './http.js';
import { InputStream, Io, OutputStream, ioInterfaces } from './io.js';
import { Preview1 } from './preview1.js';

const BILLION = 1000000000n;
const CHARACTER_DEVICE = 2;

const longFrom = (bytes, at = 0) => new DataView(bytes.buffer, bytes.byteOffset).getBigUint64(at, true);

function countOf(length) {
  if (length > 0x7fffffffn) throw new RangeError('wasi:random: too many bytes were asked for');
  return Number(length);
}

function clockInterfaces(io) {
  const { system } = io;
  return {
    'wasi:clocks/monotonic-clock': {
      now: () => system.now(1),
      resolution: () => system.resolution(1),
      subscribeInstant: (instant) => io.at(instant),
      subscribeDuration: (duration) => io.at(BigInt.asUintN(64, system.now(1) + duration)),
    },
    'wasi:clocks/wall-clock': {
      now: () => {
        const now = system.now(0);
        return { seconds: now / BILLION, nanoseconds: Number(now % BILLION) };
      },
      resolution: () => {
        const step = system.resolution(0);
        return { seconds: step / BILLION, nanoseconds: Number(step % BILLION) };
      },
    },
  };
}

function randomInterfaces({ system }) {
  const bytes = (length) => system.random(countOf(length));
  const long = () => longFrom(system.random(8));
  return {
    'wasi:random/random': { getRandomBytes: bytes, getRandomU64: long },
    'wasi:random/insecure': { getInsecureRandomBytes: bytes, getInsecureRandomU64: long },
    'wasi:random/insecure-seed': {
      insecureSeed: () => {
        const seed = system.random(16);
        return [longFrom(seed), longFrom(seed, 8)];
      },
    },
  };
}

class TerminalInput {}
class TerminalOutput {}

function cliInterfaces(io, { args, env, exit }) {
  const { system } = io;
  const isTerminal = (stream) => {
    try {
      return system.type(stream) === CHARACTER_DEVICE;
    } catch {
      return false;
    }
  };
  const output = (stream) => new OutputStream(io, { write: (bytes) => system.write(stream, bytes) });
  const input = () => new InputStream(io, {
    take: (count) => {
      const bytes = system.read(0, count);
      return bytes.length === 0 ? undefined : bytes;
    },
  });
  return {
    'wasi:cli/environment': {
      getEnvironment: () => Object.entries(env).map(([name, value]) => [name, String(value)]),
      getArguments: () => args.map(String),
      initialCwd: () => undefined,
    },
    'wasi:cli/exit': {
      exit: (status) => exit(status.tag === 'ok' ? 0 : 1),
      exitWithCode: exit,
    },
    'wasi:cli/stdin': { InputStream, getStdin: input },
    'wasi:cli/stdout': { OutputStream, getStdout: () => output(1) },
    'wasi:cli/stderr': { OutputStream, getStderr: () => output(2) },
    'wasi:cli/terminal-input': { TerminalInput },
    'wasi:cli/terminal-output': { TerminalOutput },
    'wasi:cli/terminal-stdin': {
      TerminalInput,
      getTerminalStdin: () => (isTerminal(0) ? new TerminalInput() : undefined),
    },
    'wasi:cli/terminal-stdout': {
      TerminalOutput,
      getTerminalStdout: () => (isTerminal(1) ? new TerminalOutput() : undefined),
    },
    'wasi:cli/terminal-stderr': {
      TerminalOutput,
      getTerminalStderr: () => (isTerminal(2) ? new TerminalOutput() : undefined),
    },
  };
}

class Network {}
class TcpSocket {}
class UdpSocket {}
class IncomingDatagramStream {}
class OutgoingDatagramStream {}
class ResolveAddressStream {}

function socketInterfaces() {
  const refuse = () => {
    throw 'access-denied';
  };
  return {
    'wasi:sockets/network': { Network, networkErrorCode: () => undefined },
    'wasi:sockets/instance-network': { Network, instanceNetwork: () => new Network() },
    'wasi:sockets/tcp': { TcpSocket },
    'wasi:sockets/udp': { UdpSocket, IncomingDatagramStream, OutgoingDatagramStream },
    'wasi:sockets/tcp-create-socket': { TcpSocket, createTcpSocket: refuse },
    'wasi:sockets/udp-create-socket': { UdpSocket, createUdpSocket: refuse },
    'wasi:sockets/ip-name-lookup': { ResolveAddressStream, resolveAddresses: refuse },
  };
}

// { imports, exitCode }: what to give a component, and what it left with if it
// called exit. Options: WASI, args, env, preopens, fetch (for wasi:http, with
// `suspends`), and `suspends`, to be the same as instantiate's.
export function wasi({ WASI, args = [], env = {}, preopens = {}, fetch = null, suspends = false }) {
  const system = new Preview1({ WASI, preopens });
  const io = new Io(system, suspends);
  const made = {
    exitCode: undefined,
    imports: null,
  };
  const exit = (code) => {
    made.exitCode = code;
    system.exit(code);
  };
  made.imports = {
    ...ioInterfaces(io),
    ...clockInterfaces(io),
    ...randomInterfaces(io),
    ...cliInterfaces(io, { args, env, exit }),
    ...filesystemInterfaces(io),
    ...socketInterfaces(),
    ...httpInterfaces(io, fetch),
  };
  return made;
}

// Runs a component that exports wasi:cli/run, and answers its exit code.
// `imports` are for what is not WASI's.
export async function runCommand(source, options, imports = {}) {
  const system = wasi(options);
  try {
    const { exports } = await instantiate(source, { ...system.imports, ...imports }, options);
    const command = findExport(exports, 'wasi:cli/run');
    if (typeof command?.run !== 'function') throw new TypeError('the component does not export wasi:cli/run');
    await command.run();
    return system.exitCode ?? 0;
  } catch (error) {
    if (system.exitCode !== undefined) return system.exitCode;
    if (error instanceof ComponentError) return 1;
    throw error;
  }
}
