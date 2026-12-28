"use strict";
// Random changes to objects, arrays, functions, views, wrappers and proxies and
// to their prototypes, with every read, `in`, call and write at a warm site
// held against the steps of 10.1.8 and 10.1.9 spelled over descriptors, and
// all of it, `super` and Reflect included, hashed: a line per seed.
const FIRST = 1, COUNT = 40, VERBOSE = 0;
let state = 1;
const rnd = (n) => { state ^= state << 13; state ^= state >>> 17; state ^= state << 5; return (state >>> 0) % n; };
const pick = (a) => a[rnd(a.length)];
let hash = 0, events = "";
const note = (s) => { for (let i = 0; i < s.length; i++) hash = (Math.imul(hash, 31) + s.charCodeAt(i)) | 0; };
let ids = new Map();
const nameOf = (v) => ids.has(v) ? "#" + ids.get(v) : typeof v === "function" ? "fn" : typeof v === "object" && v !== null ? "obj" : typeof v + ":" + String(v);

// Sites of constant keys: each function is one site, seen by whatever comes.
const SY = Symbol("sy"), IT = Symbol.iterator, TT = Symbol.toStringTag;
const KEYS = ["a", "b", "c", "k", "length", "name", "0", "x9", SY, IT, TT];
const readers = {
    [SY]: [(o) => o[SY], (o) => o[SY], (o) => { const { [SY]: q } = o; return q; }], [IT]: [(o) => o[Symbol.iterator], (o) => o[IT], (o) => o?.[IT]], [TT]: [(o) => o[TT], (o) => o[Symbol.toStringTag], (o) => o[TT]],
    a: [(o) => o.a, (o) => o.a, (o) => o?.a], b: [(o) => o.b, (o) => o.b, (o) => { const { b } = o; return b; }],
    c: [(o) => o.c, (o) => o.c, (o) => o["c"]], k: [(o) => o.k, (o) => o.k, (o) => o.k],
    length: [(o) => o.length, (o) => o.length, (o) => o.length], name: [(o) => o.name, (o) => o.name, (o) => o.name],
    "0": [(o) => o[0], (o) => o["0"], (o) => o[0]], x9: [(o) => o.x9, (o) => o.x9, (o) => o.x9],
};
const writers = {
    [SY]: [(o, v) => { o[SY] = v; }, (o, v) => { o[SY] = v; }], [IT]: [(o, v) => { o[IT] = v; }, (o, v) => { o[Symbol.iterator] = v; }], [TT]: [(o, v) => { o[TT] = v; }, (o, v) => { o[TT] = v; }],
    a: [(o, v) => { o.a = v; }, (o, v) => { o.a = v; }], b: [(o, v) => { o.b = v; }, (o, v) => { o.b = v; }],
    c: [(o, v) => { o.c = v; }, (o, v) => { o.c = v; }], k: [(o, v) => { o.k = v; }, (o, v) => { o.k = v; }],
    length: [(o, v) => { o.length = v; }, (o, v) => { o.length = v; }], name: [(o, v) => { o.name = v; }, (o, v) => { o.name = v; }],
    "0": [(o, v) => { o[0] = v; }, (o, v) => { o["0"] = v; }], x9: [(o, v) => { o.x9 = v; }, (o, v) => { o.x9 = v; }],
};
const callers = { a: (o) => o.a(), b: (o) => o.b(), c: (o) => o.c(), k: (o) => o.k() };
const hasers = { [SY]: (o) => SY in o, [IT]: (o) => IT in o, [TT]: (o) => TT in o, a: (o) => "a" in o, b: (o) => "b" in o, c: (o) => "c" in o, k: (o) => "k" in o, length: (o) => "length" in o, name: (o) => "name" in o, "0": (o) => 0 in o, x9: (o) => "x9" in o };
const computed = (o, k) => o[k];
const computedSet = (o, k, v) => { o[k] = v; };

let serial = 0;
const getter = (n) => function () { events += "g" + n + nameOf(this); return "got" + n; };
const setter = (n) => function (v) { events += "s" + n + nameOf(this) + nameOf(v); };
const attempt = (f) => { events = ""; let r; try { r = nameOf(f()); } catch (e) { r = "!" + e.name; } return r + "|" + events; };

// 10.1.8.1 OrdinaryGet and 10.1.9.2 OrdinarySet, in terms of descriptors.
function specGet(o, k) {
    const receiver = o;
    if (o === null || o === undefined) throw new TypeError("read");
    if (typeof o !== "object" && typeof o !== "function") {
        if (typeof o === "string" && (k === "length" || k === "0")) return k === "length" ? Object(o).length : Object(o)[0];
        o = Object.getPrototypeOf(o);
    }
    for (;;) {
        const d = Object.getOwnPropertyDescriptor(o, k);
        if (d) return "value" in d ? d.value : d.get ? Reflect.apply(d.get, receiver, []) : undefined;
        if (ArrayBuffer.isView(o) && k === "0") return undefined;
        o = Object.getPrototypeOf(o);
        if (o === null) return undefined;
    }
}
const specHas = (o, k) => {
    for (; o !== null; o = Object.getPrototypeOf(o)) {
        if (Object.getOwnPropertyDescriptor(o, k)) return true;
        if (ArrayBuffer.isView(o) && k === "0") return false;
    }
    return false;
};
// What a strict write does: "own" (the receiver's property is now v), a call of
// a setter, or a TypeError.
function specSet(o, k, v) {
    let at = o, d;
    for (; at !== null; at = Object.getPrototypeOf(at)) {
        d = Object.getOwnPropertyDescriptor(at, k);
        if (d) break;
        if (ArrayBuffer.isView(at) && k === "0") return "skip";
    }
    if (d && !("value" in d)) return d.set ? { call: d.set } : "!TypeError";
    if (d && builtin(at)) return "skip";
    if (d && !d.writable) return "!TypeError";
    if (at === o) return "own";
    return Object.isExtensible(o) ? "own" : "!TypeError";
}
// The built-ins are read-only here and not in node: nothing is written that
// one of them would refuse.
const builtins = new Set([Object.prototype, Array.prototype, Function.prototype, String.prototype, Number.prototype, Map.prototype, Date.prototype, Uint8Array.prototype, Object.getPrototypeOf(Uint8Array.prototype), RegExp.prototype]);
const builtin = (o) => builtins.has(o);

function freshObject() {
    class Base { constructor() { this.a = serial++; } b() { return "Base.b"; } get c() { events += "Base.c"; return this.k; } static k = 7; static a() { return "static a"; } }
    class Derived extends Base { constructor() { super(); this.b = serial++; } }
    switch (rnd(22)) {
        case 0: return {};
        case 1: return { a: serial++ };
        case 2: return { b: serial++, a: serial++ };
        case 3: return { a: serial++, b: 1.5, c: "s" };
        case 4: return Object.create(null);
        case 5: return new Base();
        case 6: return new Derived();
        case 7: return Base.prototype;
        case 8: return Derived.prototype;
        case 9: return Derived;
        case 10: return Base;
        case 11: return [serial++, 2, 3];
        case 12: return [];
        case 13: return function named(p, q) {};
        case 14: return new Uint8Array(3);
        case 15: return new Map([[1, 2]]);
        case 16: return Object("str");
        case 17: return { get a() { events += "lit a"; return this.b; }, k() { return "k"; } };
        case 18: { const o = {}; for (let i = 0; i < 70; i++) o["m" + i] = i; o.a = serial++; return o; }
        case 19: { const o = { a: 1, b: 2, c: 3 }; delete o.b; return o; }
        case 20: return new Proxy({ a: serial++ }, {});
        default: return () => 1;
    }
}

function run(seed) {
    state = seed * 7919 + 1; hash = 0; serial = 0; ids = new Map();
    const pool = [];
    const add = (o) => { if (!ids.has(o)) ids.set(o, ids.size); pool.push(o); };
    for (let i = 0; i < 9; i++) add(freshObject());
    const trail = [];
    const kindOf = (v) => builtin(v) ? "%" : typeof v === "function" ? "Function" : Array.isArray(v) ? "Array" : ArrayBuffer.isView(v) ? "View" : Object.prototype.toString.call(v).slice(8, -1);
    const chainOf = (v) => { const out = []; for (let q = v; q !== null && out.length < 12; q = Object.getPrototypeOf(q)) out.push(kindOf(q)); return out.join(">"); };
    const fail = (what, got, want) => {
        const id = /(\d+)\.(\w+)/.exec(what);
        const subject = id && [...ids.keys()][id[1]];
        console.log("MISMATCH seed", seed, "step", trail.length, what, "got", got, "want", want, "CHAIN", what.split(" ")[0], subject ? chainOf(subject) : "", id && id[2]); if (VERBOSE) console.log(trail.join("\n")); return false; };
    const wrap = (o) => ids.get(o);
        const S = String;
    for (let step = 0; step < 220; step++) {
        const o = pick(pool), k = pick(KEYS), n = serial++;
        const act = rnd(20);
        let did = "";
        if (act < 3) {
            const how = [{ value: n, writable: true, enumerable: true, configurable: true }, { value: n, writable: false, enumerable: true, configurable: true },
                { get: getter(n), set: setter(n), configurable: true, enumerable: rnd(2) === 1 }, { get: getter(n), configurable: true }, { set: setter(n), configurable: true }, { value: n, configurable: rnd(4) !== 0, writable: true }][rnd(6)];
            did = "define " + wrap(o) + "." + String(k) + " " + Object.keys(how).join() + (how.writable === false ? " readonly" : "");
            did += attempt(() => Object.defineProperty(o, k, how) && 1);
        } else if (act < 5) {
            did = "delete " + wrap(o) + "." + String(k) + attempt(() => delete o[k]);
        } else if (act < 7) {
            const p = rnd(6) === 0 ? null : pick(pool);
            const old = Object.getPrototypeOf(o);
            did = "proto " + wrap(o) + " " + (p === null ? null : wrap(p)) + attempt(() => Object.setPrototypeOf(o, p) && 1);
            // A chain through a Proxy may be a cycle, which no read ends in.
            let links = 0;
            for (let q = o; q !== null && links < 100; q = Object.getPrototypeOf(q)) links++;
            if (links === 100) { Object.setPrototypeOf(o, old); did += " undone"; }
        } else if (act === 7 && rnd(5) === 0 && !ArrayBuffer.isView(o)) {
            did = pick(["freeze", "seal", "preventExtensions"]);
            did += " " + wrap(o) + attempt(() => Object[did](o) && 1);
        } else if (act === 8) {
            const made = rnd(2) ? freshObject() : Object.create(o);
            add(made);
            did = "new " + wrap(made) + " proto " + nameOf(Object.getPrototypeOf(made));
        } else if (act < 15) {
            const v = pick([n, n + 0.5, "v" + n, undefined, pool[0], getter(n)]);
            if (k === "length" && (Array.isArray(o) || typeof v !== "number")) continue;
            const plan = specSet(o, k, v);
            if (plan === "skip" || ArrayBuffer.isView(o) && k === "0") continue;
            const f = rnd(4) ? pick(writers[k]) : (p, w) => computedSet(p, k, w);
            did = "write " + wrap(o) + "." + String(k) + " = " + nameOf(v);
            const got = attempt(() => f(o, v));
            let want;
            if (typeof plan === "object") want = attempt(() => { Reflect.apply(plan.call, o, [v]); });
            else want = plan === "own" ? "undefined:undefined|" : plan + "|";
            if (got !== want) return fail(did, got, want);
            if (plan === "own") {
                const d = Object.getOwnPropertyDescriptor(o, k);
                if (!d || !Object.is(d.value, v)) return fail(did + " kept", d && nameOf(d.value), nameOf(v));
            }
            did += got;
        } else did = "-";
        trail.push(did); note(did);
        if (VERBOSE === 2) console.log(step, did, hash);
        if (rnd(3) === 0) {
            const r = pick(pool), kk = pick(KEYS), w = rnd(3) ? n + 0.25 : pool[0];
            if (!builtin(o) && !((kk === "length" || kk === "0") && (ArrayBuffer.isView(o) || ArrayBuffer.isView(r)))) {
                const base = { ga() { return super.a; }, gk(q) { return super[q]; }, sa(v) { super.a = v; }, sk(q, v) { super[q] = v; }, ca() { return super.k(); } };
                Object.setPrototypeOf(base, o);
                let s = "R" + attempt(() => Reflect.get(o, kk, r)) + attempt(() => base.gk.call(r, kk)) + attempt(() => base.ga.call(r)) + attempt(() => base.ca.call(r)) + attempt(() => Reflect.has(o, kk));
                const refusedByBuiltin = (q, key) => { for (; q; q = Object.getPrototypeOf(q)) { if (Object.getOwnPropertyDescriptor(q, key)) return builtin(q); } return false; };
                const way = rnd(3), key = way === 1 ? "a" : kk;
                if (!refusedByBuiltin(o, key) && !(key === "length" && Array.isArray(r))) {
                    s += "W" + (way === 0 ? attempt(() => Reflect.set(o, kk, w, r)) : way === 1 ? attempt(() => base.sa.call(r, w)) : attempt(() => base.sk.call(r, kk, w)));
                }
                s += attempt(() => { const d = Object.getOwnPropertyDescriptor(r, key); return d && [nameOf(d.value), d.writable, d.enumerable, d.configurable].join(); });
                note(s); if (VERBOSE === 2) console.log(step, "reflect", wrap(o), wrap(r), String(kk), way, s);
            }
        }
        // Every object, at a warm site of a key or two.
        const tried = rnd(3) ? [k] : KEYS;
        for (const key of tried) {
            const which = rnd(4);
            for (const p of rnd(3) ? [o] : pool) {
                const want = attempt(() => specGet(p, key));
                const got = attempt(() => (which === 3 ? computed(p, key) : readers[key][which](p)));
                if (got !== want) return fail("read " + wrap(p) + "." + String(key) + " site " + which, got, want);
                note(got);
                const has = attempt(() => hasers[key](p)), hasWant = attempt(() => specHas(p, key));
                if (has !== hasWant) return fail("has " + wrap(p) + "." + String(key), has, hasWant);
                if (callers[key] && rnd(4) === 0) {
                    const w = attempt(() => { const f = specGet(p, key); if (typeof f !== "function") throw new TypeError("call"); return Reflect.apply(f, p, []); });
                    const g = attempt(() => callers[key](p));
                    if (g !== w) return fail("call " + wrap(p) + "." + String(key), g, w);
                }
            }
        }
        if (rnd(6) === 0) for (const p of ["str", "", 5, true, 7n]) for (const key of ["a", "length", "0", IT, TT, SY]) {
            const want = attempt(() => specGet(p, key)), got = attempt(() => readers[key][rnd(3)](p));
            if (got !== want) return fail("read primitive " + String(p) + "." + String(key), got, want);
        }
    }
    return true;
}
let bad = 0;
for (let s = FIRST; s < FIRST + COUNT && bad < 12; s++) {
    if (!run(s)) bad++;
    console.log(s, hash);
}
