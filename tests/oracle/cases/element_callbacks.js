// The callback of a typed array's methods and of the two `from`s, whatever it is.
const go = (n, f) => { let r; try { r = f(); r = r && r.length !== undefined && typeof r !== "string" ? "[" + Array.from(r, String).join() + "]" : String(r); } catch (e) { r = e instanceof Error ? e.name : "threw " + e; } console.log(n, r); };
const view = () => new Int16Array([3, 1, 4, 1, 5]);
const callbacks = {
    five: function (a, b, c, d, e) { return [a, b, c && c.length, d, e].length + (e === undefined ? 1 : 100) + (a > 3 ? 1 : 0); },
    count: function () { return arguments.length; },
    rest: (...a) => a.length,
    self: function () { "use strict"; return this === undefined ? 1 : this.k; },
    made: function () { return new.target === undefined ? 7 : 8; },
    bound: function (k, v) { return k * v; }.bind({ k: 3 }, 10),
    proxy: new Proxy((v) => v + 1, { apply: (f, t, a) => f(a[0]) * 2 }),
    math: Math.sqrt,
    klass: class { constructor() { } },
    throws: (v) => { if (v === 4) throw "four"; return v; },
    none: {},
};
for (const [name, f] of Object.entries(callbacks)) {
    for (const method of ["map", "filter", "every", "some", "find", "findIndex", "findLast", "findLastIndex", "forEach", "reduce", "reduceRight"]) {
        go(name + " " + method, () => view()[method](f, method.startsWith("reduce") ? 0 : { k: 9 }));
    }
    go(name + " from", () => Int16Array.from([3, 4], f, { k: 9 }));
    go(name + " Array.from", () => Array.from({ length: 5 }, f, { k: 9 }));
    go(name + " Array.from a list", () => Array.from([3, 4], f, { k: 9 }));
}
// Called in the middle of a construction, it is still a plain call.
class Made { constructor() { this.seen = [new Int8Array(1).map(callbacks.made)[0], Array.from([1], callbacks.made)[0], new Int8Array(2).reduce(callbacks.made, 0)]; this.own = new.target === Made; } }
console.log(JSON.stringify(new Made()));
// The view changes under its callback.
go("map writes ahead", () => { const v = view(); return v.map((x, i) => { v[i + 1] = 9; return x; }); });
go("reduce without a start", () => new Int8Array(0).reduce((a, b) => a + b));
go("big", () => new BigInt64Array([1n, 2n]).map((v) => v * 3n));
go("big from numbers", () => new BigInt64Array([1n]).map(() => 3));
let made = 0;
go("collects", () => new Float64Array(20000).map((_, i) => { const o = { i, s: "x" + i }; made += o.s.length; return o.i; }).reduce((a, b) => a + b));
console.log(made);
