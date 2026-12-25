// `yield*` in an async generator over an async iterable: each resumption goes
// to the inner iterator and its promise is awaited before the result is read.

const show = (r) => console.log(r.value, r.done);

async function* inner() {
    try {
        const got = yield 1;
        console.log("inner got", got);
        try {
            yield 2;
        } catch (e) {
            console.log("inner caught", e);
            yield 3;
        }
        return "inner result";
    } finally {
        console.log("inner finally");
    }
}

async function* outer() {
    const result = yield* inner();
    console.log("delegation value", result);
    yield* [Promise.resolve("a"), "b"];
    return "end";
}

function* closesOnRejection() {
    try {
        yield Promise.reject("no");
    } finally {
        console.log("sync closed");
    }
}

async function main() {
    const g = outer();
    show(await g.next("ignored"));
    show(await g.next("x"));
    show(await g.throw("boom"));
    show(await g.next());
    show(await g.next());
    show(await g.next());
    show(await g.next());

    const h = outer();
    await h.next();
    show(await h.return("stop"));

    const calls = [];
    const hand = {
        [Symbol.asyncIterator]() { return this; },
        next(v) {
            calls.push("next:" + v);
            return { value: calls.length, done: false };
        },
        return(v) {
            calls.push("return:" + v);
            return Promise.resolve({ value: v + "!", done: true });
        },
    };
    async function* overHand() {
        try {
            yield* hand;
        } finally {
            calls.push("outer finally");
        }
    }
    const k = overHand();
    show(await k.next("p"));
    show(await k.next("q"));
    show(await k.return("r"));
    console.log(calls.join(" "));

    const noThrow = {
        [Symbol.asyncIterator]() { return this; },
        next() { return { value: 0, done: false }; },
        return() {
            console.log("closed");
            return {};
        },
    };
    async function* overNoThrow() { yield* noThrow; }
    const t = overNoThrow();
    await t.next();
    try {
        await t.throw("lost");
    } catch (e) {
        console.log("no throw method", e instanceof TypeError);
    }

    const notObject = {
        [Symbol.asyncIterator]() { return this; },
        next() { return Promise.resolve(5); },
    };
    async function* overNotObject() { yield* notObject; }
    try {
        await overNotObject().next();
    } catch (e) {
        console.log("not an object", e instanceof TypeError);
    }

    async function* overRejection() { yield* closesOnRejection(); }
    try {
        await overRejection().next();
    } catch (e) {
        console.log("rejected", e);
    }

    const all = [];
    for await (const v of outer()) all.push(v);
    console.log(all.join(","));
}

main();
