// Oracle test: ES2026 Uint8Array Base64/Hex, Error.isError, Map/WeakMap getOrInsert*, Iterator.concat, console.time*

// 1. Uint8Array Base64 & Hex
{
    const bytes = new Uint8Array([72, 101, 108, 108, 111, 33, 251, 255]);
    const b64 = bytes.toBase64();
    const b64Url = bytes.toBase64({ alphabet: "base64url", omitPadding: true });
    const hex = bytes.toHex();
    console.log("b64:", b64, "b64url:", b64Url, "hex:", hex);

    const fromB64 = Uint8Array.fromBase64(b64);
    const fromB64Url = Uint8Array.fromBase64(b64Url, { alphabet: "base64url" });
    const fromHex = Uint8Array.fromHex(hex);
    console.log("rt-b64:", fromB64.toHex(), "rt-url:", fromB64Url.toHex(), "rt-hex:", fromHex.toHex());

    // Whitespace & loose vs strict vs stop-before-partial
    console.log("ws:", Uint8Array.fromBase64(" SGVs bG8= ").toHex());
    console.log("stop-partial:", Uint8Array.fromBase64("SGVsbG8", { lastChunkHandling: "stop-before-partial" }).toHex());
    let strictThrew = false;
    try {
        Uint8Array.fromBase64("SGVsbG8", { lastChunkHandling: "strict" });
    } catch (e) {
        strictThrew = e instanceof SyntaxError;
    }
    let oddHexThrew = false;
    try {
        Uint8Array.fromHex("abc");
    } catch (e) {
        oddHexThrew = e instanceof SyntaxError;
    }
    console.log("strict-err:", strictThrew, "odd-hex-err:", oddHexThrew);

    // setFromBase64 & setFromHex
    const dst = new Uint8Array(4);
    const r1 = dst.setFromBase64("SGVsbG8h");
    console.log("setB64:", r1.read, r1.written, dst.toHex());
    const dst2 = new Uint8Array(3);
    const r2 = dst2.setFromHex("deadbeef");
    console.log("setHex:", r2.read, r2.written, dst2.toHex());
    const partial = new Uint8Array([255, 255, 255, 255, 255]);
    let partialErr = false;
    try {
        partial.setFromBase64("MjYyZg===");
    } catch (e) {
        partialErr = e instanceof SyntaxError;
    }
    console.log("partialB64:", partialErr, partial.toHex());
}

// 2. Error.isError
{
    class MyErr extends Error {}
    const fake = Object.create(Error.prototype);
    console.log(
        "isError:",
        Error.isError(new Error("a")),
        Error.isError(new TypeError("b")),
        Error.isError(new RangeError("c")),
        Error.isError(new DOMException("d", "AbortError")),
        Error.isError(new MyErr("e")),
        Error.isError(fake),
        Error.isError({}),
        Error.isError(null),
        Error.isError("err")
    );
}

// 3. Map & WeakMap getOrInsert / getOrInsertComputed
{
    const m = new Map();
    m.set("existing", undefined);
    console.log("map-existing:", m.getOrInsert("existing", 42), m.get("existing"));
    console.log("map-missing:", m.getOrInsert("fresh", 99), m.get("fresh"));
    let calls = 0;
    const v1 = m.getOrInsertComputed("existing", () => { calls++; return 1; });
    const v2 = m.getOrInsertComputed("computed", (k) => { calls++; return k + "!"; });
    console.log("map-comp:", v1, v2, calls, m.get("computed"));

    const wm = new WeakMap();
    const k1 = { id: 1 };
    const k2 = { id: 2 };
    wm.set(k1, "preset");
    let wCalls = 0;
    console.log(
        "wm:",
        wm.getOrInsert(k1, "ignored"),
        wm.getOrInsert(k2, "inserted"),
        wm.getOrInsertComputed(k1, () => { wCalls++; return "x"; }),
        wm.getOrInsertComputed({}, (k) => { wCalls++; return typeof k; }),
        wCalls
    );
}

// 4. Iterator.concat
{
    function* gen() { yield 10; yield 20; }
    const s = new Set([30, 40]);
    const out = Iterator.concat([1, 2], gen(), [], s)
        .map((x) => x * 2)
        .toArray();
    console.log("concat:", out.join(","));
    console.log("concat-empty:", Iterator.concat().toArray().length);
}

// 5. console.time* surface (deterministic check)
{
    console.log(
        "console-time:",
        typeof console.time,
        typeof console.timeLog,
        typeof console.timeEnd
    );
    console.time("oracle-timer");
}
