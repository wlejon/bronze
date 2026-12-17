// TypedArray.prototype.set from a source that is neither a typed array nor an
// Array (23.2.3.26.2 SetTypedArrayFromArrayLike): ToObject, LengthOfArrayLike,
// then Get per index. A Proxy over a Uint8Array is the shape Node-style Buffer
// shims hand out, so a socket read arriving as one must copy like the view.

function attempt(label, fn) {
  try {
    console.log(label, fn());
  } catch (e) {
    console.log(label, "throws", e.constructor.name);
  }
}

// The trap reads from the target, as a Buffer shim's does: with an empty
// handler `length` would run its getter on the proxy and throw.
const forward = { get(target, key) { return target[key]; } };
attempt("proxy over u8", () => { const t = new Uint8Array(5); t.set(new Proxy(new Uint8Array([1, 2, 3]), forward), 1); return t.join(","); });
attempt("proxy over array", () => { const t = new Float32Array(2); t.set(new Proxy([0.5, 1.5], {})); return t.join(","); });
attempt("plain array-like", () => { const t = new Uint8Array(4); t.set({ length: 2, 0: 7, 1: "8" }); return t.join(","); });
attempt("missing index reads undefined", () => { const t = new Float64Array(3); t.set({ length: 2, 1: 4 }); return t.join(","); });
attempt("getter length", () => { const t = new Int16Array(3); t.set({ get length() { return 1; }, 0: -9 }); return t.join(","); });
attempt("string", () => { const t = new Uint8Array(5); t.set("123", 2); return t.join(","); });
attempt("number copies nothing", () => { const t = new Uint8Array(2); t.set(5); return t.join(","); });
attempt("boolean copies nothing", () => { const t = new Uint8Array(2); t.set(true); return t.join(","); });
attempt("too long", () => { new Uint8Array(2).set({ length: 3 }); return "no throw"; });
attempt("offset past end", () => { new Uint8Array(2).set({ length: 1 }, 2); return "no throw"; });
attempt("null", () => { new Uint8Array(2).set(null); return "no throw"; });
attempt("undefined", () => { new Uint8Array(2).set(undefined); return "no throw"; });
attempt("element getter throws", () => { new Uint8Array(2).set({ length: 1, get 0() { throw new SyntaxError("x"); } }); return "no throw"; });
attempt("valueOf runs per element", () => {
  const seen = [];
  const t = new Uint8Array(2);
  t.set({ length: 2, 0: { valueOf() { seen.push(0); return 3; } }, 1: { valueOf() { seen.push(1); return 4; } } });
  return t.join(",") + " " + seen.join(",");
});
attempt("bigint view", () => { const t = new BigInt64Array(2); t.set({ length: 2, 0: 1n, 1: -2n }); return t.join(","); });
attempt("bigint view rejects number", () => { new BigInt64Array(1).set({ length: 1, 0: 1 }); return "no throw"; });
