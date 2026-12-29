// oracle: run only
// A direct eval in a class or an object literal's method has the method's
// `super`, the private names of the classes around it and `new.target`, and
// in a field's initializer may not write `arguments`.
const say = (label, f) => {
  let r;
  try { r = f(); } catch (e) { r = e.name; }
  console.log(label + ':', r);
};
class Base {
  constructor(...a) { this.made = 'Base(' + a + ')'; }
  hello(who) { return 'hello ' + who + ' from ' + this.name; }
  get name() { return 'base of ' + this.id; }
  set plain(v) { this.stored = 'base setter ' + v; }
  static make() { return 'made by ' + this.name; }
}
class Derived extends Base {
  id = 7;
  #secret = 40;
  #list = { deep: [1, 2, 3] };
  static #count = 0;
  #method(a, b) { return this.#secret + a + b; }
  get #pair() { return ['pair', this.#secret]; }
  set #pair(v) { this.#secret = v * 2; }
  get #readOnly() { return 1; }
  read(text) { return eval(text); }
  arrow(text) { return (() => eval(text))(); }
  static run(text) { return eval(text); }
  get name() { return 'derived'; }
}
const d = new Derived(1, 2);
for (const text of [
  'super.hello("a")', 'super["hel" + "lo"]("b")', 'super.name', '() => super.name', '(() => super.name)()',
  'super.plain = 3; this.stored', 'super.fresh = 4; this.fresh', 'super.name = 5', 'super.fresh += 5; super.fresh',
  'delete super.name', 'typeof super.none', 'super.none()', 'super.hello`x`', 'eval("super.name")',
  '(function () { return super.name; })()', 'super()', '({ m() { return super.toString === Object.prototype.toString; } }).m()',
  'this.#secret', 'this.#secret = 1; this.#secret', 'this.#secret += 4', 'this.#secret++; ++this.#secret',
  'this.#method(1, 2)', 'this.#method?.(1, 2)', 'this.#method = 1', 'this?.#list.deep[1]', 'null?.#list.deep[1]',
  'null.#list', '({}).#secret', '#secret in this', '#secret in {}', '#secret in 1', 'this.#pair', 'this.#pair = 6; this.#secret',
  'this.#readOnly = 2', 'delete this.#secret', 'this.#nowhere', '#nowhere in this', '[this.#secret, this.#list] = [8, 9]; this.#secret',
  '({ a: this.#secret } = { a: 10 }); this.#secret', 'eval("this.#secret + 1")', '(function (o) { return o.#secret; })(this)',
  '(class { #secret = 1; read() { return this.#secret; } outer(o) { return o.#method; } }).name.length',
  'new (class { #secret = 1; read() { return this.#secret; } })().read()', 'new.target',
]) {
  say(text, () => { const r = d.read(text); return typeof r === 'function' ? r() : r; });
  say('  arrow', () => { const r = d.arrow(text); return typeof r === 'function' ? r() : r; });
}
for (const text of ['super.make()', '++this.#count', 'this.#count', 'super.prototype === Base.prototype', '#count in this']) {
  say('static ' + text, () => Derived.run(text));
}
class Late extends Base {
  constructor(text) { eval(text); }
}
for (const text of ['super(1, 2)', 'super(...[3, 4]); this.made', '(() => super(5))()', 'this', 'super.name', 'super(1); super(2)', '1']) {
  say('constructor ' + text, () => new Late(text).made);
}
class NoParent { constructor() { eval('super()'); } }
say('no parent', () => new NoParent());
const object = {
  __proto__: { greet() { return 'proto of ' + this.tag; } }, tag: 'object',
  greet(text) { return eval(text); }, async later(text) { return eval(text); }, *gen(text) { yield eval(text); },
  get got() { return eval('super.tag'); },
};
say('object super', () => object.greet('super.greet()'));
say('object super()', () => object.greet('super()'));
say('object generator', () => object.gen('super.greet()').next().value);
say('object getter', () => object.got);
let ran = false;
const field = text => () => { ran = false; class F extends Base { #p = 3; x = eval(text); static #q; } const r = new F().x; return typeof r === 'function' ? r() : r; };
for (const text of ['ran = true; arguments', 'ran = true; () => arguments', 'new.target', '() => new.target', 'super.name', 'super()',
  'this.#p', 'this.made', '(function () { return arguments.length; })(1, 2)', 'eval("arguments")', '"arguments"', '({ arguments: 1 }).arguments']) {
  say('field ' + text, field(text));
  if (ran) console.log('ran');
}
say('plain function', () => (function () { return eval('super.x'); })());
say('indirect', () => new (class { #p = 1; m() { return (0, eval)('this.#p'); } })().m());
let order = [];
const key = { toString() { order.push('key'); return 'hello'; } };
class Keys extends Base { m() { eval('super[(order.push("expr"), key)] = (order.push("value"), 1)'); } }
new Keys().m();
console.log(order.join());
object.later('super.greet()').then(v => console.log('later', v));
