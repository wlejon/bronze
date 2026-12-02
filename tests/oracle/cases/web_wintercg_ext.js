// WinterCG extended builtins: URL, URLSearchParams, Event, CustomEvent,
// EventTarget (+ AbortSignal integration), Headers (+ Response.headers), crypto

// 1. URL & URLSearchParams
const u = new URL("https://user:p%20w@EXAMPLE.COM:443/a/b/../c/./d?b=2&a=hello+world&b=3#top");
console.log("url1", u.href, u.origin, u.protocol, u.username, u.password, u.hostname, u.port, u.pathname, u.search, u.hash);
console.log("sp1", u.searchParams.get("a"), u.searchParams.get("b"), u.searchParams.getAll("b").join("|"), u.searchParams.size);

u.searchParams.append("c", "x y");
u.searchParams.set("b", "9");
u.searchParams.sort();
console.log("sp2", u.search, u.searchParams.toString(), u.searchParams.has("b", "9"), u.searchParams.has("b", "2"));
u.searchParams.delete("b", "2");
console.log("sp3", u.searchParams.has("b"));
u.searchParams.delete("b", "9");
console.log("sp4", u.search, u.searchParams.size);

u.search = "?k=1&m=2";
console.log("sp5", u.searchParams.get("k"), u.searchParams.get("m"), Array.from(u.searchParams).map(p => p.join("=")).join(","));

const rel = new URL("../api/v2?q=test", "https://example.org:8080/app/page.html");
console.log("rel", rel.href, rel.origin, rel.host, rel.port);
console.log("canParse", URL.canParse("https://a.test/x"), URL.canParse("not a url"), URL.canParse("/x", "https://a.test/y"));
const parsed = URL.parse("/z", "https://a.test/y");
console.log("parse", parsed instanceof URL, parsed.href, URL.parse(":::bad"));

let badUrl = false;
try { new URL("not-a-valid-url"); } catch (e) { badUrl = e instanceof TypeError; }
console.log("badUrl", badUrl);

const spInit = new URLSearchParams([["x", "1"], ["y", "2"]]);
const spObj = new URLSearchParams({ p: "alpha", q: "beta" });
const spSeen = [];
spObj.forEach((v, k) => spSeen.push(k + ":" + v));
console.log("spInit", spInit.toString(), spSeen.join(","));

// IDNA punycode + core-js native URL conformance check
const idnaUrl = new URL("https://\u0442\u0435\u0441\u0442/\u043f\u0443\u0442\u044c#\u0431");
const cjUrl = new URL("b?a=1&b=2&c=3", "https://a");
cjUrl.pathname = "c%20d";
let cjRes = "";
cjUrl.searchParams.forEach((v, k) => {
  cjUrl.searchParams.delete("b");
  cjRes += k + v;
});
console.log("idna", idnaUrl.host, idnaUrl.hash, cjUrl.href, cjRes);

// 2. Event, CustomEvent, EventTarget + AbortSignal
const target = new EventTarget();
const log = [];
const l1 = (e) => { log.push("l1:" + e.type + ":" + (e.target === target) + ":" + e.eventPhase); };
const l2 = { handleEvent(e) { log.push("obj:" + e.detail); } };
const lOnce = () => { log.push("once"); };
target.addEventListener("ping", l1);
target.addEventListener("ping", l1); // duplicate ignored
target.addEventListener("ping", l2);
target.addEventListener("ping", lOnce, { once: true });

const ce = new CustomEvent("ping", { detail: 42, cancelable: true });
const res1 = target.dispatchEvent(ce);
const res2 = target.dispatchEvent(new CustomEvent("ping", { detail: 99 }));
console.log("ev1", res1, res2, ce instanceof Event, ce instanceof CustomEvent, log.join("|"));

// preventDefault, passive, stopImmediatePropagation
const t2 = new EventTarget();
const log2 = [];
t2.addEventListener("go", (e) => { e.preventDefault(); log2.push("passive:" + e.defaultPrevented); }, { passive: true });
t2.addEventListener("go", (e) => { e.preventDefault(); e.stopImmediatePropagation(); log2.push("active:" + e.defaultPrevented); });
t2.addEventListener("go", () => { log2.push("unreachable"); });
const evGo = new Event("go", { cancelable: true });
const notCanceled = t2.dispatchEvent(evGo);
console.log("ev2", notCanceled, evGo.defaultPrevented, log2.join("|"));

// AbortSignal { signal } auto-removal
const ac = new AbortController();
let sigHits = 0;
t2.addEventListener("sig", () => { sigHits++; }, { signal: ac.signal });
t2.dispatchEvent(new Event("sig"));
ac.abort();
t2.dispatchEvent(new Event("sig"));
// Adding with already-aborted signal must not register
t2.addEventListener("sig", () => { sigHits += 100; }, { signal: ac.signal });
t2.dispatchEvent(new Event("sig"));
console.log("evSig", sigHits);

// 3. Headers & Response.headers
const h = new Headers({ "Content-Type": "text/plain", "X-Custom": "  foo  " });
h.append("X-Custom", "bar");
h.append("Set-Cookie", "a=1");
h.append("Set-Cookie", "b=2");
console.log("hdr1", h.get("content-type"), h.get("x-custom"), h.has("X-CUSTOM"), h.getSetCookie().join("|"));
h.set("X-Custom", "only");
h.delete("content-type");
const hEntries = [];
for (const [k, v] of h) hEntries.push(k + "=" + v);
console.log("hdr2", h.has("content-type"), h.get("x-custom"), hEntries.join(";"));

const resp = new Response("ok", { headers: [["X-Test", "yes"]] });
const rJson = Response.json({ a: 1 });
console.log("respHdr", resp.headers instanceof Headers, resp.headers.get("x-test"), rJson.headers.get("content-type"));

let badHdr = false;
try { h.set("bad header", "v"); } catch (e) { badHdr = e instanceof TypeError; }
console.log("badHdr", badHdr);

// 4. crypto.getRandomValues & crypto.randomUUID
const u8 = new Uint8Array(32);
const sameRef = crypto.getRandomValues(u8);
let nonZero = 0;
for (let i = 0; i < u8.length; i++) if (u8[i] !== 0) nonZero++;
const uuid1 = crypto.randomUUID();
const uuid2 = crypto.randomUUID();
const uuidRe = /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/;
let floatErr = "";
try { crypto.getRandomValues(new Float32Array(4)); } catch (e) { floatErr = e.name; }
let quotaErr = "";
try { crypto.getRandomValues(new Uint8Array(65537)); } catch (e) { quotaErr = e.name; }
console.log("crypto", sameRef === u8, nonZero > 0, uuidRe.test(uuid1), uuidRe.test(uuid2), uuid1 !== uuid2, floatErr, quotaErr);
