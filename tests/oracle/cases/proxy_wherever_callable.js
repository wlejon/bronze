// A Proxy of a function wherever the standard asks IsCallable.
const P = (f) => new Proxy(f, {});
const t = (name, f) => { try { console.log(name, String(f())); } catch (e) { console.log(name, e.name); } };
t("toJSON", () => Date.prototype.toJSON.call({ valueOf: () => 1, toISOString: P(() => "iso") }));
t("toLocaleString", () => Object.prototype.toLocaleString.call({ toString: P(() => "loc") }));
t("getter", () => Object.defineProperty({}, "x", { get: P(() => 5) }).x);
t("setter", () => { let g; const o = Object.defineProperty({}, "x", { set: P((v) => { g = v; }) }); o.x = 6; return g; });
t("inherited getter", () => Object.create(Object.defineProperty({}, "x", { get: P(function () { return this.y; }) }), { y: { value: 8 } }).x);
t("reflect get", () => Reflect.get(Object.defineProperty({}, "x", { get: P(function () { return this.z; }) }), "x", { z: 9 }));
t("json", () => JSON.stringify({ a: P(() => 1), b: 2, c: { toJSON: P(() => 7) }, d: [P(() => 1)] }));
t("replacer", () => JSON.stringify({ a: 1 }, P((k, v) => (k === "a" ? 3 : v))));
t("reviver", () => JSON.stringify(JSON.parse('{"a":1}', P((k, v) => (k === "a" ? 4 : v)))));
t("trap", () => new Proxy({}, { get: P(() => 11) }).q);
t("apply trap", () => new Proxy(() => 1, { apply: P(() => 12) })());
t("iterator", () => [...{ [Symbol.iterator]: P(() => ({ next: P(() => ({ done: true })) })) }].length);
t("hasInstance", () => 1 instanceof { [Symbol.hasInstance]: P(() => true) });
t("instanceof", () => ({}) instanceof P(Object));
t("map", () => [1].map(P((x) => x + 1)));
t("sort", () => [2, 1].sort(P((a, b) => a - b)));
t("then", () => { Promise.resolve({ then: P((r) => r(13)) }).then(P((v) => console.log("then", v))); return "asked"; });
t("replace", () => "ab".replace("a", P(() => "z")));
t("bind", () => P(() => 14).bind()());
t("call", () => Function.prototype.call.call(P(() => 15)));
t("apply", () => Reflect.apply(P(() => 16), null, []));
t("typeof", () => typeof P(() => 1));
t("species", () => { class A extends Array { static get [Symbol.species]() { return P(Array); } } return new A(1, 2).map((x) => x) instanceof A; });
t("array toString", () => Array.prototype.toString.call({ join: P(() => "j") }));
t("toStringTag", () => Object.prototype.toString.call(P(() => 1)));
t("mapforeach", () => { let n = 0; new Map([[1, 2]]).forEach(P((v) => { n += v; })); new Set([5]).forEach(P((v) => { n += v; })); return n; });
t("typed", () => new Uint8Array([1, 2]).map(P((x) => x * 2)));
t("from", () => Array.from([1], P((x) => x + 5)));
t("groupBy", () => JSON.stringify(Object.groupBy([1], P(() => "k"))));
t("finalization", () => typeof new FinalizationRegistry(P(() => 1)));
t("static", () => { function f() {} f.toString = P(() => "fs"); return `${f}`; });
t("extends", () => { class B extends P(class { constructor() { this.a = 17; } }) {} return new B().a; });
t("defineGetter", () => { const o = {}; o.__defineGetter__("x", P(() => 18)); return o.x; });
t("on a class", () => {
    class A { constructor(v) { this.v = v; } }
    Object.defineProperty(A.prototype, "x", {
        get: P(function () { return this.v; }), set: P(function (v) { this.v = v + 1; }), configurable: true,
    });
    const all = [new A(1), new A(2)];
    let s = 0;
    for (let i = 0; i < 300; i++) { s += all[i & 1].x; all[i & 1].x = i; }
    Object.defineProperty(A.prototype, "x", { get() { return 1000; } });
    for (let i = 0; i < 3; i++) s += all[i & 1].x;
    return s;
});
t("on an array", () => { const a = [1]; Object.defineProperty(a, 1, { get: P(() => 21) }); Object.defineProperty(a, "k", { get: P(() => 22) }); return [a[1], a.k, a.length]; });
t("on a function", () => { function f() {} Object.defineProperty(f, "k", { get: P(() => 23) }); return f.k; });
t("on a primitive", () => { Object.defineProperty(Object.create(null), "k", { get: P(() => 24) }); return "s".length; });
t("throws", () => Object.defineProperty({}, "x", { get: P(() => { throw new RangeError("g"); }) }).x);
t("trapped getter", () => Object.defineProperty({}, "x", { get: new Proxy(() => 1, { apply: (f, self, args) => typeof self + args.length }) }).x);
t("strict setter", () => { "use strict"; const o = Object.defineProperty({}, "x", { get: P(() => 1) }); o.x = 2; return "kept"; });
t("assign", () => JSON.stringify(Object.assign({}, Object.defineProperty({}, "x", { get: P(() => 25), enumerable: true }))));
t("descriptor",() => typeof Object.getOwnPropertyDescriptor(Object.defineProperty({}, "x", { get: P(() => 5) }), "x").get);
t("getter loop", () => { const o = Object.defineProperty({}, "x", { get: P(() => 5) }); let s = 0; for (let i = 0; i < 100; i++) s += o.x; return s; });
