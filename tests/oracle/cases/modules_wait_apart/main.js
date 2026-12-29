// oracle: run only
// Modules around one that awaits at its top level (ECMA-262 16.2.1.6.1.3): the
// ones that import it wait for it, the others do not, and each is evaluated
// once however many imports reach it meanwhile.
// (A built program evaluates its modules one after the other.)
import { log } from './log.js';
import { slow } from './slow.js';
import { quick } from './quick.js';
import { onSlow } from './on_slow.js';
import data from './data.json' with { type: 'json' };

log('main', slow, quick, onSlow, data.name);

async function tries(label, load) {
  try {
    const ns = await load();
    log(label, 'fulfilled', Object.keys(ns).join());
    return ns;
  } catch (e) {
    log(label, 'rejected', e.message);
  }
}

// Two at once that share a module neither has come to yet.
const [left, right] = await Promise.all([
  tries('left', () => import('./left.js')),
  tries('right', () => import('./right.js')),
]);
log('one instance', left.token === right.token, left.data === right.data);

// Two sides of a cycle at once.
await Promise.all([
  tries('ring one', () => import('./ring_one.js')),
  tries('ring two', () => import('./ring_two.js')),
]);

// A module that imports, as it is evaluated, what needs a later sibling.
await tries('asks', () => import('./asks.js'));

// One of two siblings throws without waiting: the one after it is not
// evaluated then, and is by the next import.
await tries('stops', () => import('./stops.js'));
await tries('after the throw', () => import('./not_reached.js'));

// One throws after waiting: what does not import it is evaluated all the same.
await tries('fails late', () => import('./fails_late.js'));
await tries('beside it', () => import('./beside.js'));
log('end');
