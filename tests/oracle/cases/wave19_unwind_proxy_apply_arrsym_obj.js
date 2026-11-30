'use strict';

// 1. Generators exercising nested coroutine resume / unwind cache
function* innerGen(n) {
    for (let i = 0; i < n; i++) {
        const tmp = { x: i };
        yield tmp.x;
    }
}

function* outerGen(m, n) {
    let sum = 0;
    for (let i = 0; i < m; i++) {
        for (const v of innerGen(n)) {
            sum += v;
            if (v === 3 && i === 1) break;
        }
    }
    return sum;
}

function testGenerators() {
    let total = 0;
    for (let r = 0; r < 60; r++) {
        const it = outerGen(4, 6);
        let step;
        while (!(step = it.next()).done) {
            total += step.value;
        }
        total += step.value;
    }
    console.log('gen:', total);
}

// 2. Function.prototype.apply with objects/strings/holes/mixed dense arrays
function collectInfo(a, b, c, d, e, f, g, h, i) {
    const alloc = { tag: String(b) + ':' + (c && c.k ? c.k : '') };
    return (this && this.prefix ? this.prefix : '') + alloc.tag + '|' +
           String(a) + ',' + String(d) + ',' + String(e) + ',' +
           String(f) + ',' + String(g) + ',' + String(h) + ',' + String(i);
}

function testApply() {
    const holey = new Array(4);
    holey[0] = 'z';
    holey[2] = { k: 'K' };
    const ctx = { prefix: 'P/' };
    const s0 = collectInfo.apply(ctx, []);
    const s1 = collectInfo.apply(ctx, [{ k: 'obj' }, 'txt', { k: 'm' }, 42, true, null, undefined, 'end']);
    const s2 = collectInfo.apply(ctx, holey);
    const s3 = collectInfo.apply(ctx, [1, 2, 3, 4, 5, 6, 7, 8, 9]);
    let n = 0;
    for (let r = 0; r < 100; r++) {
        n += collectInfo.apply(ctx, [{ k: 'x' }, r, { k: 'y' }]).length;
    }
    console.log('apply:', s0, s1, s2, s3, n);
}

// 3. Proxy apply traps (own trap, proto-inherited trap, getter trap, missing trap, errors, revoked)
function testProxy() {
    function target(a, b, c) {
        return a + b + (c || 0) + (this && this.bump ? this.bump : 0);
    }
    const handlerOwn = {
        apply(t, thisArg, args) {
            const alloc = { arr: args.slice() };
            return t.apply(thisArg, alloc.arr) + (Array.isArray(args) ? 10 : 0);
        }
    };
    const pOwn = new Proxy(target, handlerOwn);

    const protoHandler = {
        apply(t, thisArg, args) { return t.apply(thisArg, args) + 100; }
    };
    const handlerProto = Object.create(protoHandler);
    const pProto = new Proxy(target, handlerProto);

    const handlerGetter = {
        get apply() {
            return (t, thisArg, args) => t.apply(thisArg, args) + 200;
        }
    };
    const pGetter = new Proxy(target, handlerGetter);
    const pForward = new Proxy(target, {});

    let sum = 0;
    for (let i = 0; i < 80; i++) {
        sum += pOwn.call({ bump: 1 }, 2, 3, 4);
        sum += pProto(1, 2, 3);
        sum += pGetter(1, 2);
        sum += pForward.call({ bump: 5 }, 1, 2, 3);
    }

    let errs = 0;
    for (const h of [{ apply: 123 }, { apply: 'bad' }]) {
        try {
            new Proxy(target, h)(1, 2);
        } catch (e) {
            errs += e instanceof TypeError ? 1 : 0;
        }
    }
    const rev = Proxy.revocable(target, handlerOwn);
    const beforeRev = rev.proxy(1, 2, 3);
    rev.revoke();
    try {
        rev.proxy(1, 2, 3);
    } catch (e) {
        errs += e instanceof TypeError ? 10 : 0;
    }
    console.log('proxy:', sum, beforeRev, errs);
}

// 4. Bare array [Symbol.iterator] and non-iterator Symbol lookup
const symComments = Symbol.for('comments');
const symOther = Symbol('other');

function testArraySymbols() {
    const bare = [10, 20, 30];
    // Access non-iterator symbols BEFORE and AFTER Symbol.iterator is touched
    const pre0 = bare[symComments];
    const pre1 = bare[symOther];
    const itFn = bare[Symbol.iterator];
    const post0 = bare[symComments];

    const withOwn = [1, 2];
    withOwn[symComments] = 'own_val';

    class SubArr extends Array {}
    SubArr.prototype[symComments] = 'sub_val';
    const sub = new SubArr(1, 2, 3);

    let undefCount = 0;
    let iterHits = 0;
    for (let i = 0; i < 100; i++) {
        if (bare[symComments] === undefined) undefCount++;
        if (bare[Symbol.iterator] === itFn) iterHits++;
    }
    console.log('arrsym:', pre0, pre1, post0, withOwn[symComments], sub[symComments], undefCount, iterHits);
}

// 5. Object.getPrototypeOf, Object.create, Object.seal
function testObjectBuiltins() {
    const base = { b: 1 };
    const n1 = Object.create(null);
    n1.x = 7;
    const d1 = Object.create(base);
    d1.y = 8;
    const d2 = Object.create(base, { z: { value: 9, enumerable: true, writable: false } });

    const s1 = Object.seal({ a: 1, b: 2 });
    const s2 = Object.seal(s1);
    const protoObj = { m() { return 1; } };
    const child = Object.create(protoObj);
    const sProto = Object.seal(protoObj);

    const p1 = Object.getPrototypeOf(d1) === base;
    const p2 = Object.getPrototypeOf(n1) === null;
    const p3 = Object.getPrototypeOf(42) === Number.prototype;
    let throwStrict = false;
    try {
        s1.newProp = 99;
    } catch (e) {
        throwStrict = e instanceof TypeError;
    }
    s2.a = 42;
    console.log('obj:', p1, p2, p3, n1.x, d1.b + d1.y, d2.z, s2.a, sProto === protoObj, child.m(), throwStrict, Object.isSealed(s2));
}

testGenerators();
testApply();
testProxy();
testArraySymbols();
testObjectBuiltins();
