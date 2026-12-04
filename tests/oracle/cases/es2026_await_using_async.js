// ES2026 Explicit Resource Management: `await using` declarations, exact
// microtask tick ordering (null/undefined + sync fallback), SuppressedError
// chaining, AsyncDisposableStack.prototype.use sync-fallback returning
// undefined, for (await using ... of ...), and top-level `await using`.

function makeAsyncRes(log, name, rejectErr) {
    return {
        name,
        async [Symbol.asyncDispose]() {
            log.push("async-start:" + name);
            await Promise.resolve();
            log.push("async-end:" + name);
            if (rejectErr !== undefined) throw new Error(rejectErr);
        },
    };
}

function makeSyncRes(log, name, retVal) {
    return {
        name,
        [Symbol.dispose]() {
            log.push("sync:" + name);
            return retVal;
        },
    };
}

// 1. Exact 1-tick microtask order for `await using a = null; await using b = undefined;`.
async function testNullTick() {
    const log = [];
    Promise.resolve().then(() => log.push("t1")).then(() => log.push("t2"));
    {
        await using a = null;
        await using b = undefined;
        log.push("body:" + String(a) + ":" + String(b));
    }
    log.push("after");
    await Promise.resolve();
    console.log("null-tick:", log.join(","));
}

// 2. Sync fallback in `await using` ignores returned thenable and awaits 1 tick.
async function testSyncFallback() {
    const log = [];
    Promise.resolve().then(() => log.push("t1")).then(() => log.push("t2"));
    {
        await using r = makeSyncRes(log, "fb", {
            then() { log.push("BAD-THEN"); },
        });
        log.push("body:" + r.name);
    }
    log.push("after");
    await Promise.resolve();
    console.log("sync-fb:", log.join(","));
}

// 3. AsyncDisposableStack.prototype.use sync fallback resolves undefined (ignores thenable).
async function testStackSyncFallback() {
    const log = [];
    const stack = new AsyncDisposableStack();
    stack.use(makeSyncRes(log, "sfb", {
        then() { log.push("BAD-STACK-THEN"); },
    }));
    const res = await stack.disposeAsync();
    console.log("stack-sync-fb:", res, log.join(","));
}

// 4. Mixed `using` + `await using` LIFO order + SuppressedError chaining.
async function testMixedAndSuppressed() {
    const log = [];
    try {
        await using a = makeAsyncRes(log, "a", "err-a");
        using b = makeSyncRes(log, "b");
        await using c = makeAsyncRes(log, "c", "err-c");
        log.push("body:" + a.name + b.name + c.name);
        throw new Error("err-body");
    } catch (e) {
        console.log(
            "mixed-suppressed:",
            e instanceof SuppressedError,
            e.error.message,
            e.suppressed instanceof SuppressedError,
            e.suppressed.error.message,
            e.suppressed.suppressed.message,
            log.join(",")
        );
    }
}

// 5. `for (await using x of ...)` with continue and break.
async function testForAwaitUsing() {
    const log = [];
    const items = [makeAsyncRes(log, "x0"), makeAsyncRes(log, "x1"), makeAsyncRes(log, "x2")];
    for (await using x of items) {
        log.push("iter:" + x.name);
        if (x.name === "x0") continue;
        if (x.name === "x1") break;
    }
    console.log("for-await-using:", log.join(","));
}

await testNullTick();
await testSyncFallback();
await testStackSyncFallback();
await testMixedAndSuppressed();
await testForAwaitUsing();

// 6. Top-level `await using`.
await using topAsync = {
    async [Symbol.asyncDispose]() {
        await Promise.resolve();
        console.log("top-async-disposed");
    },
};
console.log("top-async-end:", typeof topAsync);
