// All of a class is strict code (11.2.2), in a sloppy script too: what it
// extends and its computed keys as much as its bodies. And only the class is.
const asked = (f) => { try { return String(f()); } catch (e) { return e.name; } };
const o = Object.freeze({ q: 1 });
const tries = {
  'a method key': () => { class A { [o.x = 'm']() { } } return 'ran'; },
  'a getter key': () => { class A { get [o.x = 'm']() { return 1; } } return 'ran'; },
  'a field key': () => { class A { [o.x = 'm'] = 1; } return 'ran'; },
  'a static field key': () => { class A { static [o.q = 'm'] = 1; } return 'ran'; },
  'a static field': () => { class A { static y = (o.x = 1); } return 'ran'; },
  'the heritage': () => { class A extends (o.x = Object) { } return 'ran'; },
  'the heritage of an expression': () => { const A = class extends (o.q = Object) { }; return 'ran'; },
  'a delete': () => { class A { [delete o.q]() { } } return 'ran'; },
  'a name nothing binds, in the heritage': () => { class A extends (nowhere1 = Object) { } return 'ran'; },
  'a name nothing binds, in a key': () => { class A { [nowhere2 = 'm']() { } } return 'ran'; },
  'a function made in a key': () => { let t; class A { [(t = function () { return typeof this; }, 'm')]() { } } return t.call(1); },
  'after a class': () => { class A { } o.x = 2; return 'ran'; },
  'after a class that throws': () => { try { class A extends (o.x = Object) { } } catch { } o.x = 2; return 'ran'; },
};
for (const what in tries) console.log(what + ':', asked(tries[what]));
console.log(typeof nowhere1, typeof nowhere2, Object.keys(o).join());
