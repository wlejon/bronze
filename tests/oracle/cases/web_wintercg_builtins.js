const ee = new EvalError("bad eval");
console.log(ee instanceof EvalError, ee instanceof Error, ee.name, ee.message, String(ee));

const de = new DOMException("aborted", "AbortError");
console.log(de instanceof DOMException, de instanceof Error, de.name, de.message, de.code, "stack" in de);
console.log("de_codes", DOMException.INDEX_SIZE_ERR, DOMException.NOT_FOUND_ERR, DOMException.DATA_CLONE_ERR,
            de.ABORT_ERR, DOMException.prototype.INUSE_ATTRIBUTE_ERR);

console.log(btoa("hello world"), atob("aGVsbG8gd29ybGQ="));
let btoaErr = false;
try { btoa("\u2603"); } catch (e) { btoaErr = e instanceof Error; }
console.log("btoaErr", btoaErr);

const enc = new TextEncoder();
const dec = new TextDecoder("utf-8", { fatal: true });
const utf8 = enc.encode("A\u00e9\u{1F600}");
console.log(enc.encoding, utf8.length, Array.from(utf8).join(","), dec.decode(utf8));

const dest = new Uint8Array(5);
const into = enc.encodeInto("A\u00e9\u{1F600}", dest);
console.log(into.read, into.written, Array.from(dest).join(","));

let fatalErr = false;
try { dec.decode(new Uint8Array([0xff, 0xfe])); } catch (e) { fatalErr = e instanceof TypeError; }
console.log("fatalErr", fatalErr);

const bomDec = new TextDecoder("utf-8");
console.log("bom", bomDec.decode(new Uint8Array([0xef, 0xbb, 0xbf, 0x6f, 0x6b])));

const blob = new Blob(["hello ", new Uint8Array([119, 111, 114, 108, 100])], { type: "Text/Plain" });
console.log(blob.size, blob.type, typeof Blob.prototype.bytes, typeof Response.prototype.bytes);
const sub = blob.slice(6, 11, "TEXT/CSV");
console.log(sub.size, sub.type, await sub.text());
const bbytes = await blob.bytes();
const bab = await blob.arrayBuffer();
console.log(bbytes.length, new Uint8Array(bab).length, dec.decode(bbytes));

const resp = new Response(JSON.stringify({ x: 42, ok: true }), { status: 201, statusText: "Created" });
console.log(resp.status, resp.ok, resp.statusText);
const obj = await resp.json();
console.log(obj.x, obj.ok);

const r2 = Response.json([1, 2, 3]);
console.log(r2.status, await r2.text());

const order = [];
queueMicrotask(() => order.push("mt1"));
Promise.resolve().then(() => order.push("p1"));
queueMicrotask(() => order.push("mt2"));
await Promise.resolve();
await Promise.resolve();
console.log(order.join(","));

const origTake = Iterator.prototype.take;
Object.defineProperty(Iterator.prototype, "take", {
    value: function(n) { return origTake.call(this, n); },
    enumerable: false,
    configurable: true,
    writable: true
});
console.log([10, 20, 30].values().take(2).toArray().join(","));

const StaticInitCls = class {
    static items = ["a", "b", "c"];
    static count = this.items.length * 2;
    static getter = () => this.count + 1;
};
console.log(StaticInitCls.count, StaticInitCls.getter());

// AbortController / AbortSignal
const ac = new AbortController();
let abortedEvents = 0;
const onAbort = () => { abortedEvents++; };
ac.signal.addEventListener("abort", onAbort, { once: true });
const ac2 = new AbortController();
const combined = AbortSignal.any([ac.signal, ac2.signal]);
console.log("ac_init", ac.signal instanceof AbortSignal, ac.signal.aborted, combined.aborted);
ac.abort("custom_stop");
console.log("ac_after", ac.signal.aborted, ac.signal.reason, combined.aborted, combined.reason, abortedEvents);
let threwAbort = "";
try { combined.throwIfAborted(); } catch (e) { threwAbort = e; }
const preAborted = AbortSignal.abort();
console.log("ac_throw", threwAbort, preAborted.aborted, preAborted.reason instanceof DOMException, preAborted.reason.name);

// structuredClone (cycles, Map/Set, shared ArrayBuffer, transfer, DataCloneError)
const orig = { a: 1, m: new Map([["k", 7]]), s: new Set([3, 4]), d: new Date(1700000000000), r: /ab+/gi };
orig.self = orig;
const ab = new ArrayBuffer(4);
const v1 = new Uint8Array(ab);
const v2 = new Uint8Array(ab, 2, 2);
v1.set([10, 20, 30, 40]);
orig.v1 = v1;
orig.v2 = v2;
const cloned = structuredClone(orig, { transfer: [ab] });
console.log(
    "clone",
    cloned !== orig,
    cloned.self === cloned,
    cloned.m.get("k"),
    cloned.s.has(4),
    cloned.d.getTime(),
    cloned.r.source,
    cloned.r.flags,
    ab.byteLength,
    cloned.v1.buffer === cloned.v2.buffer,
    Array.from(cloned.v1).join(","),
    Array.from(cloned.v2).join(",")
);
let cloneFnErr = "";
try { structuredClone(() => {}); } catch (e) { cloneFnErr = e.name; }
console.log("clone_err", cloneFnErr);

// ReadableStream (start, async pull, strategy.size, desiredSize, getReader, for-await)
const chunks = [{ items: [1, 2] }, { items: [3] }, { items: [4, 5, 6] }];
let idx = 0;
let initialDesired = -1;
const rs = new ReadableStream(
    {
        start(ctrl) {
            initialDesired = ctrl.desiredSize;
            ctrl.enqueue(chunks[idx++]);
        },
        pull(ctrl) {
            if (idx < chunks.length) {
                ctrl.enqueue(chunks[idx++]);
            } else {
                ctrl.close();
            }
        }
    },
    { highWaterMark: 10, size: (c) => c.items.length }
);
const reader = rs.getReader();
const got1 = [];
while (true) {
    const { value, done } = await reader.read();
    if (done) break;
    got1.push(...value.items);
}
console.log("rs_reader", initialDesired, rs.locked, got1.join(","));

const rs2 = new ReadableStream({
    start(ctrl) {
        ctrl.enqueue("x");
        ctrl.enqueue("y");
        ctrl.close();
    }
});
const got2 = [];
for await (const chunk of rs2) {
    got2.push(chunk);
}
console.log("rs_forawait", rs2.locked, got2.join(","));
