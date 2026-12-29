import { log } from './log.js';
log('slow starts');
await new Promise((done) => setTimeout(done, 5));
log('slow ends');
export const slow = 'slow';
