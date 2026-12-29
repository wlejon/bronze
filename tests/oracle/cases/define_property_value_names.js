// `{ value: function () {} }` names the function "value" (13.2.5.5 with 8.4.5),
// whether or not the descriptor is ever made.
const o = {};
Object.defineProperty(o, 'plain', { value: function () {} });
Object.defineProperty(o, 'arrow', { value: () => 1, enumerable: true });
Object.defineProperty(o, 'cls', { value: class {} });
Object.defineProperty(o, 'own', { value: function mine() {} });
Object.defineProperty(o, 'inside', { value: (function () {}) });
Object.defineProperty(o, 'comma', { value: (0, function () {}) });
Object.defineProperties(o, {
  several: { value: function () {}, writable: true },
  more: { value: class { static name = 'itself'; } },
});
for (const k of ['plain', 'arrow', 'cls', 'own', 'inside', 'comma', 'several', 'more']) {
  const d = Object.getOwnPropertyDescriptor(o, k);
  console.log(k, JSON.stringify(d.value.name), d.writable, d.enumerable, d.configurable);
}

// The target, then the values, and only then is the target looked at.
const log = [];
const say = (what, v) => (log.push(what), v);
try {
  Object.defineProperty(say('target', 1), 'x', { value: say('value') });
} catch (e) { log.push(e.name); }
try {
  Object.defineProperties(say('target', null), { a: { value: say('a') }, b: { value: say('b') } });
} catch (e) { log.push(e.name); }
// One refused leaves those before it defined.
const some = Object.defineProperty({}, 'b', { value: 1 });
try {
  Object.defineProperties(some, { a: { value: say('a', 1) }, b: { value: say('b', 2) }, c: { value: say('c', 3) } });
} catch (e) { log.push(e.name); }
log.push(Object.getOwnPropertyNames(some).join());
log.push(Object.defineProperty(some, 'd', {}) === some, 'd' in some, String(some.d));
console.log(log.join(' '));
