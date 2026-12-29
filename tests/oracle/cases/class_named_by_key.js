// 8.4.5: a class without a name of its own takes that of what it is put in, a
// computed key too, and has it before any of its static elements asks for it.
// So a static `name` is defined after it and is what stays (V8 has it the
// other way round for a method and a computed key).
const k = 'key', s = Symbol('sym');
const o = {
  [k]: class { static n = this.name; static { this.b = this.name; } },
  [s]: class { static n = this.name; },
  [k + 1]: class { static name() { return 1; } },
  [k + 2]: class { static name = 'mine'; },
  [k + 3]: class Own { static n = this.name; },
  [k + 4]: class extends Object { static n = this.name; },
};
console.log(o[k].n, o[k].b, o[k].name, '|', o[s].n, o[s].name);
console.log(typeof o.key1.name, o.key2.name, o.key3.n, o.key3.name, o.key4.n);
console.log(Object.getOwnPropertyNames(o[k]).join());
class A {
  [k] = class { static n = this.name; };
  static [k] = class { static n = this.name; static { this.b = this.name; } };
  static [s] = class { static n = this.name; };
}
console.log(new A().key.n, A.key.n, A.key.b, A[s].n);
