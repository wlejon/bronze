// 10.2.2: of a class that extends nothing, a new object has its fields, private methods and accessors
// before the constructor's parameters are bound.
class Plain { x = 1; constructor(a = this.x) { this.a = a; } }
console.log(new Plain().a);

class Hidden { #x = 2; constructor({ a = this.#x } = {}) { this.a = a; } }
console.log(new Hidden().a);

class Listed { #x = 3; constructor([a = this.#x]) { this.a = a; } }
console.log(new Listed([]).a);

class Method { #m() { return 4; } constructor({ a = this.#m() }) { this.a = a; } }
console.log(new Method({}).a, new Method({ a: 5 }).a);

class Accessor { get #m() { return 6; } constructor(a = this.#m) { this.a = a; } }
console.log(new Accessor().a);

class Arrow { #m() { return 7; } constructor({ a = () => this.#m() }) { this.a = a; } }
console.log(new Arrow({}).a());

const order = [];
class Order { x = order.push("field"); constructor({ a }) { order.push("body"); } }
new Order({ get a() { order.push("parameter"); return 1; } });
console.log(order.join(" "));

// Nothing can tell when these are added.
class Quiet {
    #here = [];
    #count = 0;
    #add(x) { this.#here.push(x); return ++this.#count; }
    constructor({ first, second = 9 }) { this.#add(first); this.#add(second); }
    get all() { return this.#here.join() + " " + this.#count; }
}
console.log(new Quiet({ first: 8 }).all);

class Derived extends Plain {
    #m() { return 10; }
    constructor({ a }) { super(a); this.b = this.#m(); }
}
const d = new Derived({ a: 11 });
console.log(d.a, d.b);
