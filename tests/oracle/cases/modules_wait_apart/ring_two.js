import { log } from './log.js';
import { one } from './ring_one.js';
await 0;
log('ring two');
export function two() { return 2; }
export const both = () => one() + two();
