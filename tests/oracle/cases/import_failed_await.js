// oracle: run only
// A module whose top-level `await` is rejected has failed, not waited: a program
// that handles the import's rejection ends as any other.
import('./import_failed_await/late.mjs').then(() => console.log('no'), e => console.log(e.message));
import('./import_failed_await/late.mjs').then(() => console.log('no'), e => console.log('again', e.message));
