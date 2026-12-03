// Subclasses of the WinterCG Event, CustomEvent and EventTarget: the instance
// takes the subclass's prototype (NewTarget's), keeps its class fields, and
// still works as an event / a target.

class Tagged extends Event {
  tag = "t";
  constructor(type, init) {
    super(type, init);
    this.extra = 7;
  }
  describe() { return this.type + ":" + this.tag + ":" + this.extra; }
}
class Twice extends Tagged {}
class Detailed extends CustomEvent {
  seen = true;
}
class Bus extends EventTarget {
  count = 0;
  constructor() {
    super();
    this.addEventListener("ping", () => { this.count++; });
  }
}

const t = new Tagged("go", { bubbles: true });
console.log(
  "event",
  t.constructor.name,
  Object.getPrototypeOf(t) === Tagged.prototype,
  t instanceof Event,
  t.type,
  t.bubbles,
  t.describe()
);

const w = new Twice("again");
console.log("deeper", w.constructor.name, w instanceof Tagged, w.describe());

const d = new Detailed("data", { detail: { n: 3 } });
console.log("custom", d.constructor.name, d instanceof CustomEvent, d.detail.n, d.seen);

const b = new Bus();
b.dispatchEvent(new Event("ping"));
b.dispatchEvent(new Tagged("ping"));
console.log("target", b.constructor.name, b instanceof EventTarget, b.count);

const plain = new Event("x");
console.log("plain", plain.constructor.name, Object.getPrototypeOf(plain) === Event.prototype);
