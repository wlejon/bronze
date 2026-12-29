// oracle: run only
// What an import() of a module gives after the module, or the cycle of imports
// it is in, has thrown or run past a top-level await (ECMA-262 16.2.1.6.1.3).
// Every later import throws the same, and nothing runs a second time.

const errors = [];
async function tries(label, load) {
  try {
    const ns = await load();
    console.log(label, 'fulfilled', Object.keys(ns).join());
  } catch (e) {
    if (!errors.includes(e)) errors.push(e);
    console.log(label, 'rejected', e.message, errors.indexOf(e));
  }
}

async function run() {
  // The one that throws starts only after another's await.
  await tries('user', () => import('./user.js'));
  await tries('throws', () => import('./throws.js'));
  await tries('user again', () => import('./user.js'));
  await tries('before it', () => import('./waits.js'));

  // A cycle that ends well, entered at one side and imported at the other.
  await tries('ring one', () => import('./ring_one.js'));
  await tries('ring two', () => import('./ring_two.js'));

  // A cycle that throws without waiting: its member that ran throws too.
  await tries('sync root', () => import('./sync_root.js'));
  await tries('sync member', () => import('./sync_member.js'));

  // And one that throws after waiting.
  await tries('late root', () => import('./late_root.js'));
  await tries('late member', () => import('./late_member.js'));
}

run();
