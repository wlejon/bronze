// A call or a `new` of something that cannot be: the error names it as the source does.
const o = { a: {}, f: () => ({}), list: [] };
let u, cb;
const say = (f) => { try { f(); console.log('no throw'); } catch (e) { console.log(e.name + ': ' + e.message); } };
say(() => o.a.foo(1));
say(() => u());
say(() => new o.a.K(1));
say(() => new u);
say(() => o?.a.foo?.bar() ?? o.a.baz());
say(() => o
    .a
    .chain(3));
say(() => o.a.tag`x`);
say(() => { const é = 'ü'; o.a.née(é); });
say(() => o.a.foo(o.f(), () => 1));
say(() => o.a[0]());
say(() => o.a.spread(...[1, 2]));
say(() => u(...[1]));
say(function () { return this.q(); }.bind(o));
// What a builtin calls is not what the program's own call names.
say(() => [1].map(o.a.cb));
say(() => o.list.forEach(cb));
// Warm code, compiled, with the member there until it is not.
const run = (x) => x.go(2) + 1;
let sum = 0;
for (let i = 0; i < 20000; i++) sum += run({ go: (n) => n });
console.log(sum);
say(() => run({}));
const hot = (g) => g(1);
for (let i = 0; i < 20000; i++) sum += hot((n) => n);
say(() => hot(undefined));
say(() => hot(7));
try { u(); } catch (e) { console.log(e.message); }
