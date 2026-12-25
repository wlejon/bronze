import lib, { add } from './lib.cjs';
import * as ns from './lib.cjs';

console.log(add(2, 3), lib.cycle, lib.data, lib.code);
console.log(lib.late(), lib.late());
console.log(lib.esm.default, lib.esm.two, lib.esm.__esModule);
console.log(ns.default === lib, 'add' in ns);
