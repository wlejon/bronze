// Properties inherited through a link that keeps members beside its shape (an
// array, a function, a view), by every way of reading and writing one.
"use strict";
const t = (f) => { try { return String(f()); } catch (e) { return e.name; } };
console.log(Object.getPrototypeOf(7n) === BigInt.prototype, (7n).__proto__ === BigInt.prototype);

// An absent answer a site remembered, and a computed write or delete after it.
{
    const o = { a: 1, b: 2 }, read = (x) => x.b;
    delete o.b;
    const before = [read(o), read(o), read(o)];
    const k = "b";
    o[k] = 5;
    const after = read(o);
    delete o[k];
    o["z" + 1] = 9;
    console.log(String(before), after, read(o));
}

const s = Symbol("s");
class Base { get c() { return "c of " + (this.tag ?? typeof this); } set x(v) { this.log = v; } get [s]() { return "s of " + (this.tag ?? typeof this); } }
for (const [name, make] of Object.entries({ array: () => [1, 2], fn: () => function () {}, arrow: () => () => 1, view: () => new Uint8Array(2), wrapper: () => Object("ab") })) {
    const link = Object.setPrototypeOf(make(), Base.prototype);
    link.own = 1;
    const o = Object.setPrototypeOf({ tag: name }, link);
    const p = new Proxy(Object.setPrototypeOf({ tag: name + " proxied" }, link), {});
    const home = Object.setPrototypeOf({ tag: name + " home", g() { return super.c; }, gs() { return super[s]; }, w(v) { super.x = v; }, w2(v) { super.fresh = v; }, w3(v) { super.c = v; }, w4(v) { super[s] = v; } }, link);
    for (const [how, x] of [["object", o], ["proxy", p], ["link", link]]) {
        x.x = how;
        console.log(name, how, x.c, x[s], x.log, "c" in x, s in x, "x" in x, t(() => { x.c = 1; }), t(() => { x[s] = 1; }), Reflect.set(x, "c", 1), Reflect.set(x, s, 1), Reflect.get(x, "c", { tag: "receiver" }), Object.keys(x).filter((q) => !/^\d$/.test(q)).join());
    }
    home.w(3); home.w2(4);
    console.log(name, "super", home.g(), home.gs(), home.log, Object.hasOwn(home, "fresh"), Object.hasOwn(link, "fresh"), t(() => home.w3(1)), t(() => home.w4(1)));
}

// A function's own `length` and `name` once it is not extensible, or deleted.
{
    const f = Object.preventExtensions(function f(a, b) {});
    Object.defineProperty(f, "length", { value: 9 });
    Object.defineProperty(f, "name", { value: "g", enumerable: true });
    console.log(f.length, f.name, Object.keys(f).join(), t(() => Object.defineProperty(f, "other", { value: 1 })));
    const parent = Object.assign(function parent(a) {}, { v: 1 }), child = Object.setPrototypeOf(() => 1, parent);
    delete child.length; delete child.name;
    console.log(child.length, child.name, child.v);
}

// A receiver's own element keeps the attributes a definition gave it.
{
    const a = Object.defineProperty([1], 0, { value: 1, enumerable: false });
    console.log(Reflect.set({}, 0, 5, a), JSON.stringify(Object.getOwnPropertyDescriptor(a, 0)));
    a[s] = 1;
    console.log(delete a[s], s in a, t(() => delete Object.freeze(Object.assign([], { [s]: 1 }))[s]));
}
// A write a proxy forwards answers for itself, whoever the receiver is.
{
    const target = Object.freeze({ a: 1 }), p = new Proxy(target, {});
    console.log(Reflect.set(p, "a", 2, target), Reflect.set(p, "b", 2, target), Reflect.set(p, "b", 2, 5), Reflect.set(p, s, 2, target));
}
