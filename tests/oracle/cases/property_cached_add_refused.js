"use strict";
// A constructor's `this.p = x` adds the property from its cache once it is
// warm. The add must still ask the prototypes when a name of theirs has become
// read-only, however that came about and whatever holds their properties by then.
const seen = [];
function family() {
    class Top {}
    class Mid extends Top {}
    const make = (x) => { const o = Object.create(Mid.prototype); o.p = x; return o; };
    const warm = (times) => {
        for (let i = 0; i < times; i++) {
            try { seen.push(Object.keys(make(i)).join() || "none"); } catch (e) { seen.push(e.name); }
        }
    };
    return { Top, Mid, warm };
}
const { Top, Mid, warm } = family();
for (const link of [Mid.prototype, Top.prototype]) {
    for (const writable of [true, false, true, false]) {
        Object.defineProperty(link, "p", { value: 0, writable, configurable: true });
        warm(3);
    }
    delete link.p;
    warm(3);
    Object.defineProperty(link, "p", { set(v) { seen.push("set " + v); }, configurable: true });
    warm(2);
    Object.defineProperty(link, "p", { get() { return 1; }, set: undefined, configurable: true });
    warm(2);
    delete link.p;
    warm(2);
    console.log(seen.splice(0).join(" "));
}
for (const how of ["preventExtensions", "seal", "freeze"]) {
    for (const deletedFirst of [false, true]) {
        const f = family();
        f.Top.prototype.p = 5;
        f.Top.prototype.other = 1;
        if (deletedFirst) delete f.Top.prototype.other;
        f.warm(3);
        Object[how](f.Top.prototype);
        f.warm(2);
        console.log(how, deletedFirst, seen.splice(0).join(" "));
    }
}
