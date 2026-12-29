// oracle: run only
// import() is answered when it is made: its module is found, compiled, run and
// refused then, once for the realm (ECMA-262 13.3.10, 16.2.1.8).
const attempt = async f => { try { return await f(); } catch (e) { return e; } };
const log = globalThis.log = [];

const p = import('./once.js');
log.push('after the call');
const [a, b] = [await p, await import('./' + ['once', 'js'].join('.'))];
console.log(a === b, a.value, log.join(', '));

// What a module threw is every later import's answer.
const first = await attempt(() => import('./throws.js'));
const second = await attempt(() => import('./throws.js'));
console.log(first === second, first.message, log.filter(l => l === 'throws ran').length);
console.log((await attempt(() => import('./imports-throws.js'))) === first);

// A file that is broken or missing is refused where it is asked for.
console.log((await attempt(() => import('./broken.js'))).name);
console.log((await attempt(() => import('./missing.js'))).name);
console.log((await attempt(() => import({ toString() { throw new RangeError('spec'); } }))).name);

// Options: evaluated after the specifier, and checked.
console.log((await import('./data.json', { with: { type: 'json' } })).default.n);
console.log((await attempt(() => import('./once.js', 1))).name);
console.log((await attempt(() => import('./once.js', { with: { type: 3 } }))).name);
console.log((await attempt(() => import('./once.js', { with: { color: 'red' } }))).name);
console.log((await import('./once.js', {})) === a);

// A module that awaits; and, once this one has run, one that imports it back.
console.log((await import('./waits.js')).value);
export const mine = 'of the entry';
(async () => {
  await null;
  console.log((await import('./back.js')).read());
  console.log((await import('./main.js')).mine, Object.keys(await import('./main.js')));
})();
