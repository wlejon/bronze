// A function's `name` and `length` are configurable own properties
// (ECMA-262 10.2.9, 10.2.10): a delete takes them away, and what is read then
// is Function.prototype's.
"use strict";
const seen = (f) => [f.name, f.length, Object.hasOwn(f, "name"), "length" in f, Reflect.ownKeys(f).join()];
const say = (label, f) => console.log(label, JSON.stringify(seen(f)));

function plain(a, b) {}
say("whole", plain);
console.log(delete plain.name, delete plain.name);
say("no name", plain);
console.log(delete plain["length"], Object.getOwnPropertyDescriptor(plain, "length"));
say("neither", plain);

console.log(Reflect.set(plain, "length", 5), Reflect.set(plain, "name", "written"));
say("assigned", plain);
Object.defineProperty(plain, "name", { value: "defined", configurable: true });
say("defined", plain);
delete plain.name;
say("deleted again", plain);

const defined = function (x) {};
Object.defineProperty(defined, "length", { value: 9 });
console.log(defined.length, Reflect.deleteProperty(defined, "length"), defined.length);

const arrow = (a) => a;
delete arrow.length;
say("arrow", arrow);
class C { constructor(a) {} static s() {} }
delete C.name;
console.log(JSON.stringify([C.name, C.length, Object.hasOwn(C, "name")]));
const setter = Object.getOwnPropertyDescriptor({ set v(x) {} }, "v").set;
delete setter.length;
say("setter", setter);

class Static { static name() { return "method"; } }
console.log(typeof Object.getOwnPropertyDescriptor(Static, "name").value, Static.name());
const writable = Object.defineProperty(function f() {}, "name", { writable: true });
writable.name = "changed";
console.log(writable.name, JSON.stringify(Object.getOwnPropertyDescriptor(writable, "name")));

const frozen = Object.freeze(function kept(a) {});
console.log(Reflect.deleteProperty(frozen, "name"), frozen.name);
const other = function (a, b, c) {};
console.log(other.length, other.name);
console.log((plain.toString() + "").slice(0, 14));

// bind reads both of what it wraps.
const bound = plain.bind(null);
console.log(JSON.stringify([bound.name, bound.length]));
const renamed = Object.defineProperty(function f(a, b) {}, "name", { value: "renamed" }).bind(null, 1);
console.log(renamed.name, renamed.length);
console.log(Reflect.ownKeys(class { static name() {} }).join(), Reflect.ownKeys(class { static length = 1; }).join());
const longer = Object.defineProperty(function f(a, b) {}, "length", { value: 7 }).bind(null, 1);
console.log(longer.name, longer.length);
const numbered = Object.defineProperty(function f(a, b) {}, "name", { value: 5 }).bind();
console.log(JSON.stringify(numbered.name), numbered.length);
