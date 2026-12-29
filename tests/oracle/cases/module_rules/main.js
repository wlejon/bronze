// The rules of modules: what `export *` offers, whose a name is, what an
// import's assignment does, the order files run in, and the namespace's own
// internal methods (ECMA-262 16.2.1, 10.4.6).
import './first.js';
export { third } from './third.js';
import * as ns from './stars.js';
import { count, bump, list, Named } from './counter.js';
import { loop } from './cycle.js';
import { later as Later, seen } from './reader.js';

const attempt = f => { try { return f(); } catch (e) { return e.name + ': ' + e.message; } };

console.log('order', globalThis.order.join(' '));

// Two stars that disagree offer nothing; two that reach one binding offer it.
console.log(Object.keys(ns), 'clash' in ns, 'same' in ns, 'loop' in ns);
console.log(loop);

// A name another file does not declare is the global's, not the entry's.
const hidden = 'the entry\'s';
console.log(seen, hidden);
export class LaterClass {}
export { LaterClass as later };
console.log(typeof Later, new Later() instanceof LaterClass, LaterClass.name);

// Everything an assignment evaluates is evaluated, and the store throws.
let ran = 0;
console.log(attempt(() => { count = (ran++, 5); }), ran);
console.log(attempt(() => { count += (ran++, 5); }), ran);
console.log(attempt(() => { count++; }), attempt(() => { --count; }));
console.log(attempt(() => { [count] = [9]; }), attempt(() => { ({ a: { b: count } } = { a: { b: 9 } }); }));
console.log(attempt(() => { for (count of [1]); }), attempt(() => { count &&= 0; }));
console.log(attempt(() => count ||= ran++), ran, attempt(() => list ??= ran++), ran);
console.log(attempt(() => { Named = null; }), attempt(() => { ns = null; }));
bump();
console.log(count, this);

// 10.4.6: every own property fixed, none to add, no prototype to change.
const tag = Symbol.toStringTag;
console.log(Reflect.set(ns, 'same', 1), Reflect.set(ns, 'none', 1), Reflect.set(ns, tag, 1));
console.log(Reflect.deleteProperty(ns, 'same'), Reflect.deleteProperty(ns, 'none'), Reflect.deleteProperty(ns, tag));
console.log(attempt(() => { delete ns.same; }), attempt(() => delete ns.none));
console.log(Reflect.defineProperty(ns, 'same', {}), Reflect.defineProperty(ns, 'same', { value: ns.same }));
console.log(Reflect.defineProperty(ns, 'same', { value: 0 }), Reflect.defineProperty(ns, 'same', { writable: false }));
console.log(Reflect.defineProperty(ns, 'none', {}), Reflect.defineProperty(ns, tag, { value: 'Module' }));
console.log(Reflect.setPrototypeOf(ns, null), Reflect.setPrototypeOf(ns, {}), Object.setPrototypeOf(ns, null) === ns);
console.log(Object.hasOwn(ns, tag), Object.hasOwn(ns, 'same'), Object.getOwnPropertyDescriptor(ns, tag));
console.log(Object.getOwnPropertyNames(ns), ns[0], 0 in ns, Reflect.set({ __proto__: ns }, 'same', 1));

// A binding still uninitialized throws wherever its property is described.
import * as self from './main.js';
console.log(attempt(() => Object.keys(self)));
console.log(attempt(() => Object.hasOwn(self, 'late')), 'late' in self);
console.log(Object.getOwnPropertyNames(self));
export let late = 1;
console.log(Object.hasOwn(self, 'late'));

// `await` in what a class extends and in a computed name.
class Waited extends (await Array) { [await 'sum']() { return this.length; } }
console.log(new Waited(3).sum());
