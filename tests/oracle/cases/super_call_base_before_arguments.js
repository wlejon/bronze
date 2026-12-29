// 13.3.7.1: what `super(...)` constructs is the prototype the constructor has
// before the arguments are evaluated, whatever they change; whether that is a
// constructor is asked after them.
class A { constructor(...a) { this.made = 'A' + a.length; } }
class C { constructor(...a) { this.made = 'C' + a.length; } }
const swaps = (of, to) => { Object.setPrototypeOf(of, to); return 1; };

class Plain extends A { constructor() { super(swaps(Plain, C)); } }
console.log(new Plain().made, new Plain().made);

class Spread extends A { constructor() { super(...[swaps(Spread, C), 2]); } }
console.log(new Spread().made, new Spread().made);

class InArrow extends A { constructor() { const go = () => super(swaps(InArrow, C)); go(); } }
console.log(new InArrow().made, new InArrow().made);

class Either extends A { constructor(x) { if (x) super(swaps(Either, C), 2); else super(swaps(Either, A)); } }
console.log(new Either(true).made, new Either(false).made, new Either(true).made);

class Twice extends A {
  constructor() {
    super();
    try { super(swaps(Twice, C)); } catch (e) { this.threw = e.constructor.name; }
  }
}
const twice = new Twice();
console.log(twice.made, twice.threw, new Twice().made);

let asked = 0;
class OfNull extends null { constructor() { super(asked++); } }
try { new OfNull(); } catch (e) { console.log(e.constructor.name, asked); }

class Getter extends A { constructor(o) { super(o.x); } }
console.log(new Getter({ get x() { return swaps(Getter, C); } }).made, new Getter({}).made);
