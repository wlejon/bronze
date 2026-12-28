// `super.x` needs no `extends`: an instance element looks from
// %Object.prototype%, a static one from %Function.prototype%.
class Base {
  constructor() {
    this.own = super.hasOwnProperty("own");
  }
  hasOwnProperty() {
    return "shadowed";
  }
  viaSuper() {
    return super.hasOwnProperty("own");
  }
  toString() {
    return "Base:" + super.toString();
  }
  get missing() {
    return super.missing;
  }
  write() {
    super.written = 5;
    return this.written;
  }
  later() {
    return () => super["to" + "String"].call([]);
  }
  static call() {
    return "own call";
  }
  static inherited() {
    return super.call === Function.prototype.call;
  }
}
const b = new Base();
console.log(b.own, b.hasOwnProperty(), b.viaSuper());
console.log(String(b), b.missing, b.write(), b.later()());
console.log(Base.call(), Base.inherited());

// A class made many times over has a home of its own each time.
const make = (tag) =>
  class {
    toString() {
      return tag + super.toString();
    }
  };
console.log([1, 2].map((n) => String(new (make(n))())).join(" "));

// The home object's prototype is read at the call.
class Moved {
  greet() {
    return super.greet ? super.greet() : "nobody";
  }
}
const m = new Moved();
console.log(m.greet());
Object.setPrototypeOf(Moved.prototype, { greet: () => "moved" });
console.log(m.greet());

// A derived class inside a method that uses the outer `super`.
class Outer {
  run() {
    class Inner extends Outer {
      run() {
        return "inner";
      }
      up() {
        return typeof super.run;
      }
    }
    return new Inner().up() + " " + typeof super.run;
  }
}
console.log(new Outer().run());

// Rest parameters that are patterns.
const first = (...[a, b = 9]) => [a, b];
function named(x, ...{ length, 0: head }) {
  return [x, length, head];
}
console.log(first(1), first(1, 2, 3), named("x", "h", "t"), named("x"));
console.log(first.length, named.length);
console.log((({ k }, ...[[deep]]) => k + deep)({ k: 1 }, [2]));
