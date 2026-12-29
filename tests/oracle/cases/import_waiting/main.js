// oracle: run only
// An import() of a module still waiting at a top-level `await` waits for it,
// and so does a program that imports it; what it throws is every asker's.
import('./late.js').then(ns => console.log('late', ns.v));
import('./over.js').then(ns => console.log('over', ns.read()));
import('./fails.js').catch(e => console.log(e.message));
import('./fails.js').catch(e => console.log('again', e.message));
setTimeout(() => import('./fails.js').catch(e => console.log('later', e.message)), 20);
