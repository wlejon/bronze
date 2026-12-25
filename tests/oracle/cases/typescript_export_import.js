// TypeScript's `export import x = require()`: the binding is the file's own
// and an export of it.
import { shape, area, double } from './typescript_export_import/middle.mts';

console.log(shape.name, shape.sides);
console.log(area(3), double(4));
