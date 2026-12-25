import { which, dep } from 'modular';
import browsers from 'browsers';
import single from 'single';
import required from './requires.cjs';

console.log(which, dep);
console.log(required.which);
console.log(single.which);
console.log(browsers.impl, browsers.fs, browsers.server);
