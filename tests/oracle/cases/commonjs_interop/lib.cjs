'use strict';
console.log('lib runs', module.id === __filename, this === exports);
const cycle = require('./cycle.cjs');
exports.add = (a, b) => a + b;
exports.cycle = cycle.seen;
exports.data = require('./data.json').list.length;
exports.late = () => require('./late.cjs');
exports.esm = require('./esm.mjs');
try {
  require('./nothing.cjs');
} catch (e) {
  exports.code = e.code;
}
