// What a class extends and its computed keys are code of the function around
// it: `this`, `arguments`, `new.target` and `super` are that function's there,
// also where nothing else in it asks for them.
class Base { hi() { return 'hi'; } static of() { return 'of'; } }
const o = {
  Base,
  key: 'k',
  heritage() { return new (class extends this.Base { })().hi(); },
  declared() { class A extends this.Base { } return new A().hi(); },
  method() { class A { [this.key]() { return 1; } } return Object.getOwnPropertyNames(A.prototype).join(); },
  field() { return Object.keys(new (class { [this.key] = 1; })()).join(); },
  fixed() { return Object.keys(class { static [this.key] = 1; }).join(); },
  getter() { return Object.getOwnPropertyNames(class { static get [this.key]() { return 1; } }).includes('k'); },
  arrow() { const f = () => class extends this.Base { }; return new (f())().hi(); },
  inner() { return class { [(() => this.key)()]() { } [this.key + 2]() { } }; },
};
for (const name of ['heritage', 'declared', 'method', 'field', 'fixed', 'getter', 'arrow']) console.log(name, o[name]());
console.log(Object.getOwnPropertyNames(o.inner().prototype).join());

function args() { return new (class extends arguments[0] { })().hi(); }
function key() { return Object.getOwnPropertyNames(class { static [arguments[0]]() { } }).pop(); }
function both() { class A extends arguments[0] { [arguments[1]]() { return arguments.length; } } return new A().k(1, 2, 3); }
console.log(args(Base), key('z'), both(Base, 'k'));

function Made() { this.C = class { static [new.target === undefined ? 'called' : 'made'] = 1; }; }
console.log(Object.keys(new Made().C).join());
class D extends Base {
  m() { return Object.getOwnPropertyNames(class { static [super.hi()]() { } }).pop(); }
  static s() { return Object.getOwnPropertyNames(class { static [super.of()]() { } }).pop(); }
}
console.log(new D().m(), D.s());
class E extends Base { constructor() { const A = class { static [(super(), 'x')] = 1; }; this.keys = Object.keys(A).join(); } }
console.log(new E().keys);
