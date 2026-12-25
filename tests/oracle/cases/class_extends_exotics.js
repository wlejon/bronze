// A subclass of a builtin that builds its own object: the instance is that
// object, with the subclass's prototype.

// Date
class Day extends Date {
  constructor(...args) { super(...args); this.tag = "day"; }
  iso() { return this.toISOString().slice(0, 10); }
  static named(text) { return new this(text); }
}
const d = new Day(Date.UTC(2020, 1, 29));
console.log(d.iso(), d.tag, d.getTime());
console.log(d instanceof Day, d instanceof Date, Object.getPrototypeOf(d) === Day.prototype);
console.log(d.constructor.name, Object.prototype.toString.call(d), Object.keys(d).join());
console.log(JSON.stringify(d), d - new Day(d) === 0, new Date(d).getTime() === d.getTime());
console.log(Day.named("2021-03-04T00:00:00Z").iso(), Day.UTC(1970, 0, 2), typeof Day.now());
class Later extends Day { iso() { return "later " + super.iso(); } }
const later = new Later(0);
console.log(later.iso(), later instanceof Later, later.tag, Object.getPrototypeOf(Later) === Day);
d.setUTCFullYear(2024);
console.log(d.iso(), isNaN(new Day("nonsense")), typeof Date());

// String
class Name extends String {
  shout() { return this.toUpperCase() + "!"; }
  get first() { return this[0]; }
}
const n = new Name("ada");
console.log(n.shout(), n.first, n.length, n[1], `${n}`, n + "x");
console.log(n instanceof Name, n instanceof String, typeof n, n.constructor === Name);
console.log(Object.keys(n).join(), [...n].join("-"), JSON.stringify({ n }), n == "ada");
console.log(new Name().length, Name.fromCharCode(65), Object.prototype.toString.call(n));
n.extra = 1;
try { (function () { "use strict"; n.length = 9; })(); } catch (e) { console.log(e.constructor.name, n.length, n.extra); }

// Number and Boolean
class Meters extends Number {
  constructor(v, unit = "m") { super(v); this.unit = unit; }
  toString() { return super.toString() + this.unit; }
}
const m = new Meters("12.5");
console.log(m + 1, `${m}`, m.toFixed(2), m.unit, m > 12, m instanceof Meters, Meters.MAX_SAFE_INTEGER);
class Flag extends Boolean { flip() { return !this.valueOf(); } }
console.log(new Flag(0).flip(), new Flag(1).flip(), new Flag(0) ? "truthy" : "falsy", new Flag(1) instanceof Flag);

// Object: the argument is ignored when a subclass constructs.
class Thing extends Object { constructor(v) { super(v); this.v = v; } }
const inner = { a: 1 };
const thing = new Thing(inner);
console.log(thing !== inner, thing instanceof Thing, thing.v === inner, "a" in thing);

// The errors, with their options.
for (const Base of [Error, TypeError, RangeError, SyntaxError, EvalError, URIError, ReferenceError]) {
  class Mine extends Base { get code() { return "E_" + this.name; } }
  const e = new Mine("why", { cause: 7 });
  console.log(e.code, e.message, e.cause, e instanceof Mine, e instanceof Base, e instanceof Error,
    Object.getPrototypeOf(e) === Mine.prototype, String(e));
}
class Many extends AggregateError { count() { return this.errors.length; } }
const many = new Many([1, 2, 3], "several");
console.log(many.count(), many.message, many instanceof Many, many instanceof AggregateError);

// Reflect.construct with another NewTarget, which is how transpiled classes do it.
// The Map is given no entries: it would store them with a `set` that Wrapped has not.
function Wrapped() {}
Wrapped.prototype.hello = function () { return "hello " + Object.prototype.toString.call(this); };
for (const [Base, args] of [[Date, [5]], [String, ["ab"]], [Number, [3]], [Boolean, [true]], [Map, []]]) {
  const made = Reflect.construct(Base, args, Wrapped);
  console.log(Base.name, made.hello(), made instanceof Wrapped, made instanceof Base);
}
console.log(Date.prototype.getTime.call(Reflect.construct(Date, [5], Wrapped)));
console.log(String.prototype.valueOf.call(Reflect.construct(String, ["ab"], Wrapped)));
function NoProto() {}
NoProto.prototype = 3;
console.log(Object.getPrototypeOf(Reflect.construct(Date, [5], NoProto)) === Date.prototype);

// ES5 inheritance written by a compiler.
function wrapNative(Base) {
  function Wrapper() { return Reflect.construct(Base, arguments, Object.getPrototypeOf(this).constructor); }
  Wrapper.prototype = Object.create(Base.prototype, { constructor: { value: Wrapper, writable: true, configurable: true } });
  return Object.setPrototypeOf(Wrapper, Base);
}
class Stamp extends wrapNative(Date) { year() { return this.getUTCFullYear(); } }
console.log(new Stamp(0).year(), new Stamp(0) instanceof Stamp);

// The abstract typed array can be extended and not constructed.
const TypedArray = Object.getPrototypeOf(Uint8Array);
class View extends TypedArray {}
try { new View(1); } catch (e) { console.log(e.constructor.name); }
console.log(Object.getPrototypeOf(View.prototype) === TypedArray.prototype);

// Proxy has no prototype to extend.
try { class P extends Proxy {} console.log("made", P); } catch (e) { console.log(e.constructor.name); }

// Prototypes of the builtins are as they were.
console.log(Object.getPrototypeOf(new Date(0)) === Date.prototype, Object.getPrototypeOf(new String("")) === String.prototype);
