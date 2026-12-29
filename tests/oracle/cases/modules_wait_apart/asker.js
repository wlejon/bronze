import { log } from './log.js';
const { answer } = await import('./needs_later.js');
log('asker', answer);
