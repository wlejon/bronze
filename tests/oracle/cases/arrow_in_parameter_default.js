// An arrow in a parameter's default has the `this`, `arguments` and `new.target` of the function whose
// parameter it is.
function Made({ a = () => this }) { this.a = a; }
const made = new Made({});
console.log(made.a() === made);

function Plain(a = () => this) { this.a = a; }
const plain = new Plain();
console.log(plain.a() === plain);

const box = {
    n: 1,
    first(f = () => this.n) { return f(); },
    second({ f = () => this.n } = {}) { return f(); },
    third([f = () => () => this.n]) { return f()(); },
    inner() { return ((x = this.n) => x)(); },
    deeper() { return (() => ((x = this.n) => x)())(); },
    both(f = () => this.n, g = () => f() + this.n) { const h = () => this.n; return g() + h(); },
};
console.log(box.first(), box.second(), box.third([]), box.inner(), box.deeper(), box.both());

function given(a, f = () => arguments.length) { return f(); }
console.log(given(1), given(1, undefined, 3));

function target(f = () => new.target) { return { is: f() === target }; }
console.log(new target().is, target().is);

class Base { constructor(f = () => this.v) { this.v = 2; this.f = f; } }
class Derived extends Base { constructor(f = () => this.v + 1) { super(f); } }
console.log(new Base().f(), new Derived().f());

function* steps(f = () => this.n) { yield f(); }
console.log(steps.call(box).next().value);
(async function (f = () => this.n) { console.log(await f()); }).call(box);
