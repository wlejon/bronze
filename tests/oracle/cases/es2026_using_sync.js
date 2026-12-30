// ES2026 Explicit Resource Management: sync `using` declarations, LIFO order,
// SuppressedError chaining, loops, TDZ, contextual identifier uses, and
// Math.sumPrecise RequireObjectCoercible.

function makeRes(log, name, throwErr) {
    return {
        name,
        [Symbol.dispose]() {
            log.push("dispose:" + name);
            if (throwErr !== undefined) throw new Error(throwErr);
        },
    };
}

// 1. Block scope LIFO order + null/undefined no-op + outer var mutation.
{
    const log = [];
    let outer = 0;
    {
        using a = makeRes(log, "a");
        using b = null;
        using c = undefined;
        using d = makeRes(log, "d");
        outer = 42;
        log.push("body:" + a.name + ":" + String(b) + ":" + String(c) + ":" + d.name);
    }
    console.log("block:", log.join(","), "outer=" + outer);
}

// 2. Comma BindingList + return unwinding.
{
    const log = [];
    function f() {
        using x = makeRes(log, "x"), y = makeRes(log, "y");
        log.push("in-f");
        return x.name + y.name;
    }
    const r = f();
    console.log("return:", r, log.join(","));
}

// 3. Body throw + 2 throwing disposers -> SuppressedError chain.
{
    const log = [];
    try {
        using first = makeRes(log, "first", "err-first");
        using second = makeRes(log, "second", "err-second");
        log.push("before-throw");
        throw new Error("err-body");
    } catch (e) {
        console.log(
            "suppressed:",
            e instanceof SuppressedError,
            e.error.message,
            e.suppressed instanceof SuppressedError,
            e.suppressed.error.message,
            e.suppressed.suppressed.message,
            log.join(",")
        );
    }
}

// 4. AddDisposableResource throws on non-object or missing Symbol.dispose ->
// earlier resources still dispose and failing binding stays uninitialized.
{
    const log = [];
    try {
        using ok = makeRes(log, "ok");
        using bad = 123;
        log.push("unreachable:" + ok.name + bad);
    } catch (e) {
        console.log("bad-prim:", e instanceof TypeError, log.join(","));
    }
}
{
    const log = [];
    try {
        using ok = makeRes(log, "ok2");
        using missing = {};
        log.push("unreachable:" + ok.name + missing);
    } catch (e) {
        console.log("bad-obj:", e instanceof TypeError, log.join(","));
    }
}

// 5. for (using r = ...; ...; ...) disposes once on loop exit / break.
{
    const log = [];
    let i = 0;
    for (using r = makeRes(log, "for-head"); i < 3; i++) {
        log.push("iter:" + i + ":" + r.name);
        if (i === 1) break;
    }
    console.log("for-init:", log.join(","));
}

// 6. for (using r of iterable) disposes per iteration; continue does not close
// iterator; break & throw dispose resource BEFORE iterator.return().
{
    const log = [];
    function makeIter(items) {
        let idx = 0;
        return {
            [Symbol.iterator]() {
                return {
                    next() {
                        if (idx >= items.length) return { done: true, value: undefined };
                        return { done: false, value: items[idx++] };
                    },
                    return() {
                        log.push("iter-return");
                        return { done: true, value: undefined };
                    },
                };
            },
        };
    }
    for (using r of makeIter([makeRes(log, "i0"), makeRes(log, "i1"), makeRes(log, "i2")])) {
        log.push("body:" + r.name);
        if (r.name === "i0") continue;
        if (r.name === "i1") break;
    }
    console.log("for-of-break:", log.join(","));

    const log2 = [];
    try {
        for (using r of makeIter([makeRes(log2, "t0"), makeRes(log2, "t1")])) {
            log2.push("body:" + r.name);
            throw new Error("boom");
        }
    } catch (e) {
        console.log("for-of-throw:", e.message, log2.join(","));
    }
}

// The name a `for`-`of` head declares is in its dead zone where the iterable is.
{
    let x = { [Symbol.dispose]() {} };
    try {
        for (using x of [x]) console.log("for-of-dead: ran");
    } catch (e) {
        console.log("for-of-dead:", e.name);
    }
}

// 7. Contextual `using` remains a valid identifier everywhere else.
{
    function using(v) { return v + 1; }
    const obj = { using: 10 };
    let out = using(5) + obj.using;
    let sum = 0;
    {
        let using = 0;
        for (using of [3, 4, 5]) sum += using;
    }
    console.log("contextual:", out, sum);
}

// 8. Top-level using disposes at module exit.
using topRes = {
    [Symbol.dispose]() {
        console.log("top-level-disposed");
    },
};
console.log("top-level-end:", typeof topRes);
