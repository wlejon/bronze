// Components from JavaScript: values through the canonical ABI, resources both
// ways, imports by the name of their interface, and a command of WASI.
import { Component, instantiate, instantiateSync } from '../../../src/wasm/component/index.js';
import { runCommand } from '../../../src/wasm/component/wasi/index.js';
import { hello, imports, values } from './wasm_component/bytes.js';

const show = (value) =>
  JSON.stringify(value, (key, x) => (typeof x === 'bigint' ? `${x}n` : ArrayBuffer.isView(x) ? Array.from(x) : x));

function attempt(label, body) {
  try {
    console.log(label, show(body()));
  } catch (e) {
    console.log(label, `${e.name}: ${e.message}`);
  }
}

const { exports } = instantiateSync(values);
attempt('echo', () => exports.echo('h\u00e9llo \u2713'));
attempt('echo nothing', () => exports.echo(''));
attempt('all', () => exports.all({
  color: 'green',
  marks: { aB: true },
  shape: { tag: 'number', val: 1.5 },
  name: { tag: 'some', val: undefined },
  outcome: { tag: 'err', val: 'no' },
  pair: [255, -3n],
  nums: [1, 65535],
  words: ['a', '', '\u00fc'],
  letter: '\u00e9',
  ratio: 0.1,
}));
attempt('letter', () => exports.letter('\u{1f600}').length);
attempt('two letters', () => exports.letter('ab'));
attempt('color', () => exports.color('red'));
attempt('no color', () => exports.color('blue'));
attempt('long', () => exports.long(-5n));
attempt('join', () => [
  exports.join({ tag: 'nothing' }), exports.join({ tag: 'number', val: 1.5 }), exports.join({ tag: 'big', val: 7n }),
]);
attempt('nested', () => exports['test:nested/iface@0.1.0'].g('z'));

const counter = new exports.Counter(41);
console.log(counter instanceof exports.Counter, exports.Counter.name, counter.value(), exports.dropped());
counter[Symbol.dispose]();
console.log(exports.dropped());
attempt('disposed of', () => counter.value());

const component = new Component(imports);
console.log(component.imports.map((one) => `${one.name} ${one.kind}`).join(), component.exports[0].name);
const giving = (get) => ({
  log: (text) => console.log('log', text),
  'my:pkg/things': {
    Thing: class {
      get() {
        return get();
      }
      [Symbol.dispose]() {
        console.log('dropped');
      }
    },
  },
});
attempt('missing', () => instantiateSync(component, {}));
attempt('ok', () => instantiateSync(component, giving(() => 7)).exports.run());
attempt('err', () => instantiateSync(component, giving(() => {
  throw 'abcd';
})).exports.run());
const broken = instantiateSync(component, giving(() => {
  throw new RangeError('mine');
}));
attempt('thrown', () => broken.exports.run());
attempt('after a trap', () => broken.exports.run());
attempt('a promise', () => instantiateSync(component, giving(async () => 8)).exports.run() === 8);

// As much of node:wasi's class as a command that prints asks of it.
class WASI {
  initialize({ exports: { memory } }) {
    const view = new DataView(memory.buffer);
    this.wasiImport.fd_write = (fd, vectors, count, result) => {
      const from = view.getUint32(vectors, true);
      const size = view.getUint32(vectors + 4, true);
      console.log(`fd ${fd}`, show(new TextDecoder().decode(new Uint8Array(memory.buffer, from, size))));
      view.setUint32(result, size, true);
      return 0;
    };
  }
  wasiImport = { fd_prestat_get: () => 8 };
}

async function main() {
  const waiting = await instantiate(component, giving(async () => {
    await null;
    return 8;
  }), { suspends: true });
  console.log(await waiting.exports.run());
  console.log('exit code', await runCommand(hello, { WASI }));
}
main();
