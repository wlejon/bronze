// A field's initializer is a function of the class's scope (15.7.14), run
// before the constructor's parameters have values: it sees none of the
// constructor's names, whatever those are, and is over before a default is
// evaluated. And a function it makes is named by the field, also by a computed
// or a private one.
const log = [];
const note = (x) => { log.push(x); return x; };
const show = (what) => { console.log(what + ':', log.join(' ') || 'nothing'); log.length = 0; };

const y = 'outer';
class Base {}
class OfParameter { x = y; constructor(y) { this.z = y; } }
class OfVar { x = () => y; constructor() { var y = 'body'; this.z = y; } }
class OfLet { x = y; constructor() { let y = 'body'; this.z = y; } }
class OfPattern { #x = y; constructor({ y }) { this.z = y; } get x() { return this.#x; } }
class Derived extends Base { x = y; constructor(y) { super(); this.z = y; } }
class InBlock extends Base { x = y; constructor(c) { if (c) { let y = 'block'; super(); this.z = y; } else super(); } }
class InArrow extends Base { x = y; constructor(c) { const go = (y) => { super(); this.z = y; }; go(c); } }
for (const C of [OfParameter, OfVar, OfLet, OfPattern, Derived, InBlock, InArrow]) {
  const a = new C(C === OfPattern ? { y: 'given' } : 'given');
  console.log(C.name, typeof a.x === 'function' ? a.x() : a.x, a.z);
}
const args = 'mine';
console.log(new (class extends Base { x = args; })(1, 2).x);

class Ordered { a = note('field'); constructor(b = note('default'), { c } = note({ c: 1 })) { note('body'); this.d = [b, c]; } }
console.log(Object.keys(new Ordered()).join());
log[2] = 'pattern';
show('order');
class Reads { a = 1; constructor(b = this.a + 1) { this.b = b; } }
console.log(new Reads().b);
class Plain { a = 1; b = []; constructor(o = {}, n = 2) { this.o = o; this.n = n; } }
console.log(JSON.stringify(new Plain()));

const k = 'key';
class Named {
  [k] = () => 1; ['text'] = function () {}; c = class {}; [k + 2] = class {}; [Symbol.iterator] = () => 1;
  static [k + 's'] = () => 1;
  #p = () => 1; static #q = () => 1;
  names() { return [this.key.name, this.text.name, this.c.name, this.key2.name, this[Symbol.iterator].name, Named.keys.name, this.#p.name, Named.#q.name]; }
}
console.log(new Named().names().join());
