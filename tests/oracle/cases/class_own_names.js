// What a class's own names are where its head is evaluated (15.7.14): its name
// is bound and has no value yet, and a private name in what it extends is one
// of a class around it, whatever this one declares.
const asked = (f) => { try { return String(f()); } catch (e) { return e.name; } };
class Made { constructor() { this.made = 1; } }
const tries = {
  'a private name in the heritage': () => {
    class A { #x = Made; m() { class B extends this.#x { #x = 5; g() { return this.#x; } } return new B().g() + ' ' + new B().made; } }
    return new A().m();
  },
  'a private method, and a function made there': () => {
    class A {
      #m() { return Made; } get #g() { return 'outer'; }
      t() { let later; class B extends (later = () => this.#g, this.#m()) { #m() { return 'own'; } get #g() { return 'own'; } u() { return this.#m() + this.#g; } } return new B().u() + ' ' + later(); }
    }
    return new A().t();
  },
  'one in a key is its own': () => {
    class A { #x = 1; m() { const a = this; class B { #x = 2; static [asked(() => a.#x)] = 1; } return Object.keys(B); } }
    return new A().m();
  },
  'typeof its name in a key': () => { class A { [typeof A]() { } } return 'ran'; },
  'its name in a key': () => { class A { static [String(A)] = 1; } return 'ran'; },
  'its name in the heritage': () => { class A extends A { } return 'ran'; },
  'typeof it in the heritage': () => { class A extends (typeof A, Made) { } return 'ran'; },
  'a function made in a key, later': () => { let f; class A { [(f = () => A, 'm')]() { } } const was = A; A = 1; return f() === was; },
  'an assignment there': () => { let f; class A { [(f = () => { A = 1; }, 'm')]() { } } return f(); },
};
for (const what in tries) console.log(what + ':', asked(tries[what]));
