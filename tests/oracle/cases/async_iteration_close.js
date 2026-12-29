// How a `for await` closes its iterator (7.4.13 AsyncIteratorClose), and what a
// `yield*` of an async generator does with a `return` it is resumed with
// (27.6.3.8, 27.5.3.7). Where the value of that `return` is refused, the
// standard has the inner iterator's `throw` called; V8 calls its `next`.
const log = [];
const say = (...a) => log.push(a.join(' '));
const it = (ret, n = 3) => {
  let i = 0;
  const o = { next() { return { value: i, done: i++ >= n }; }, [Symbol.asyncIterator]() { return this; } };
  if (ret !== undefined) o.return = ret;
  return o;
};
const shown = async (name, f) => {
  try { say(name, 'gives', String(await f())); } catch (e) { say(name, 'throws', e && e.name ? e.name : String(e)); }
};
const leaves = (ret) => async () => { for await (const x of it(ret)) break; return 'after'; };
const throws = (ret) => async () => { for await (const x of it(ret)) throw 'body'; };
const returns = (ret) => async () => { for await (const x of it(ret)) return 'body'; };

(async () => {
  const rets = {
    'nothing': undefined,
    'null': null,
    'an object': () => ({}),
    'a promise of an object': () => Promise.resolve({}),
    'a number': () => 1,
    'a promise of a number': () => Promise.resolve(1),
    'a rejection': () => Promise.reject('closing'),
    'a throw': () => { throw 'closing'; },
    'no function': 5,
    'a getter that throws': 'getter',
  };
  for (const name in rets) {
    let ret = rets[name];
    const make = (f) => async () => {
      if (ret !== 'getter') return f(ret)();
      const o = it(undefined);
      Object.defineProperty(o, 'return', { get() { throw 'getting'; } });
      if (f === leaves) { for await (const x of o) break; return 'after'; }
      if (f === throws) { for await (const x of o) throw 'body'; }
      for await (const x of o) return 'body';
    };
    await shown(name + ', break', make(leaves));
    await shown(name + ', throw', make(throws));
    await shown(name + ', return', make(returns));
  }

  // What the inner `return` is given, and what the outer one gives.
  const inner = (ret) => ({
    [Symbol.asyncIterator]() { return this; },
    next(v) { say('next', String(v)); return { value: 'v', done: false }; },
    return: ret,
    throw(e) { say('throw', String(e)); return { value: 'thrown', done: true }; },
  });
  const outer = async function* (o) { try { return 'result ' + (yield* o); } finally { say('finally'); } };
  const show = async (name, p) => { try { const r = await p; say(name, String(r.value), r.done); } catch (e) { say(name, 'rejects', e && e.name ? e.name : String(e)); } };
  const thenable = { then(f) { say('then'); f('resolved'); } };
  const kinds = {
    'done': (v) => { say('return', typeof v, String(v)); return { value: 'end', done: true }; },
    'done, of a promise': (v) => { say('return', typeof v); return { value: Promise.resolve('end'), done: true }; },
    'done, of a rejection': (v) => { say('return', typeof v); const p = Promise.reject('bad'); p.catch(() => { }); return { value: p, done: true }; },
    'not done': (v) => { say('return', typeof v); return { value: 'more', done: false }; },
    'none': undefined,
    'no object': () => 3,
  };
  for (const kind in kinds) {
    for (const [what, sent] of [['a value', () => 'given'], ['a promise', () => Promise.resolve('given')], ['a thenable', () => thenable], ['a rejection', () => Promise.reject('refused')]]) {
      const g = outer(inner(kinds[kind]));
      say('--', kind + ',', what);
      await show('first', g.next('ignored'));
      await show('return', g.return(sent()));
      await show('after', g.next());
    }
  }

  // Ticks: the order against other jobs.
  const order = [];
  const ticks = async (name, n) => { for (let i = 0; i < n; i++) { await null; order.push(name + i); } };
  const g = outer(inner(kinds.done));
  await g.next();
  const t = ticks('t', 12);
  await g.return('x').then(() => order.push('returned'));
  await t;
  say(order.join(' '));
  const plain = (async function* () { yield 1; })();
  await plain.next();
  order.length = 0;
  const t2 = ticks('t', 8);
  await plain.return('x').then(() => order.push('returned'));
  await t2;
  say(order.join(' '));
  console.log(log.join('\n'));
})();
