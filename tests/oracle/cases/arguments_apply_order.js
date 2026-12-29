// `f.apply(this argument, arguments)` reads `apply` before the `this` argument
// is evaluated (13.3.6.1), in a function that only hands its arguments on.
const log = [];
const seen = {
  get apply() {
    log.push('read');
    return (t, list) => log.push('call ' + t + ' ' + list.length);
  },
};
const say = (what) => (log.push(what), what);
function forwards() { return seen.apply(say('this'), arguments); }
forwards();
forwards(1, 2);
forwards(...new Array(20));

// A function's own `apply` that the `this` argument puts there comes too late.
function sum(a, b) { return a + b; }
function late() {
  return sum.apply(Object.defineProperty(sum, 'apply', { configurable: true, value: () => 'late' }), arguments);
}
log.push(late(1, 2), late(1, 2));
delete sum.apply;

// Nothing to read it of: the `this` argument is not evaluated.
function none(f) { return f.apply(say('never'), arguments); }
for (const f of [undefined, null]) {
  try { none(f); } catch (e) { log.push(e.name); }
}
// No function there: it is evaluated, and then the call throws.
function noFunction(f) { return f.apply(say('evaluated'), arguments); }
try { noFunction({}); } catch (e) { log.push(e.name); }

// The `this` argument throws.
function throwing() { return sum.apply((() => { throw new RangeError(); })(), arguments); }
try { throwing(1); } catch (e) { log.push(e.name); }
console.log(log.join('\n'));
