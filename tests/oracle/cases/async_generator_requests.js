// 27.6.3: the requests made of an async generator, and what each is answered
// and when.
const AG = Object.getPrototypeOf(async function* () {}).prototype;
async function* counts() { yield 1; yield 2; }
const it = counts();
console.log(it instanceof counts, Object.getPrototypeOf(it) === counts.prototype, AG.constructor === Object.getPrototypeOf(counts));
const show = (what, p) => p.then(v => console.log(what, JSON.stringify(v)), e => console.log(what, 'threw', e.name, e.message === 'broken'));
const broken = Promise.resolve(1);
Object.defineProperty(broken, 'constructor', { get() { throw new Error('broken'); } });
const log = [];
const turn = (n, p) => p.then(() => log.push(n), () => log.push(n + '!'));
(async () => {
  for (const m of ['next', 'return', 'throw']) for (const v of [undefined, {}, function* () {}()]) {
    await AG[m].call(v).then(() => console.log('no'), e => console.log(m, e instanceof TypeError));
  }
  await show('return broken', counts().return(broken));
  await show('return promise', counts().return(Promise.resolve(7)));
  await show('return rejected', counts().return(Promise.reject(new RangeError('r'))));
  const all = counts();
  await Promise.all([show('a', all.next()), show('b', all.return(Promise.resolve('x'))), show('c', all.next()),
                     show('d', all.throw(new Error('t'))), show('e', all.return(broken)), show('f', all.next())]);
  async function* bare() { return; }
  async function* undef() { return undefined; }
  async function* end() {}
  async function* boom() { throw 1; }
  turn('bare', bare().next()); turn('undef', undef().next()); turn('end', end().next()); turn('boom', boom().next());
  let p = Promise.resolve(); for (const n of [1, 2, 3, 4]) p = p.then(() => log.push(n));
  await p; await 0; console.log(log.join(' '));
  async function* tidy() { try { yield 1; } finally { yield 'cleanup'; } }
  const g = tidy(); await g.next(); await show('closing', g.return(5)); await show('closed', g.next()); await show('after', g.next());
})();
