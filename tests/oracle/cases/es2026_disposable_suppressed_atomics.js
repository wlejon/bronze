// ES2025/ES2026: SuppressedError, DisposableStack, AsyncDisposableStack,
// Iterator/AsyncIterator disposal, and Atomics.pause

// 1. SuppressedError
const se = new SuppressedError("new-err", "old-err", "both failed");
console.log("se:", se instanceof Error, se instanceof SuppressedError, se.name, se.message, se.error, se.suppressed);
console.log("se keys:", JSON.stringify(Object.keys(se)), SuppressedError.length);

// 2. DisposableStack (LIFO, use/adopt/defer/move/SuppressedError chaining)
const log = [];
const stack = new DisposableStack();
console.log("ds tag:", Object.prototype.toString.call(stack), stack.disposed);
console.log("ds sym same:", DisposableStack.prototype[Symbol.dispose] === DisposableStack.prototype.dispose);
const r1 = stack.use({ id: 1, [Symbol.dispose]() { log.push("use:1"); } });
const rNull = stack.use(null);
const rUndef = stack.use(undefined);
const r2 = stack.adopt(2, (v) => log.push("adopt:" + v));
stack.defer(() => log.push("defer:3"));
console.log("ds returns:", r1.id, rNull, rUndef, r2);
stack.dispose();
stack.dispose();  // idempotent
console.log("ds disposed:", stack.disposed, log.join(","));

let afterDisposeErr = "";
try { stack.defer(() => {}); } catch (e) { afterDisposeErr = e.name; }
console.log("ds after dispose:", afterDisposeErr);

// Move
const moveLog = [];
const sA = new DisposableStack();
sA.defer(() => moveLog.push("moved-1"));
const sB = sA.move();
console.log("ds moved flags:", sA.disposed, sB.disposed, moveLog.length);
sB.dispose();
console.log("ds moved ran:", moveLog.join(","));

// SuppressedError chaining
const sErr = new DisposableStack();
sErr.defer(() => { throw new Error("first-registered"); });
sErr.defer(() => { throw new Error("second-registered"); });
try {
  sErr.dispose();
} catch (e) {
  console.log("ds suppressed:", e instanceof SuppressedError, e.error.message, e.suppressed.message);
}

// 3. Iterator.prototype[Symbol.dispose]
let iterClosed = false;
function* gen() {
  try { yield 1; yield 2; } finally { iterClosed = true; }
}
const g = gen();
g.next();
g[Symbol.dispose]();
console.log("iter dispose:", iterClosed);

// 4. Atomics.pause
console.log("pause len:", Atomics.pause.length);
console.log("pause undef:", Atomics.pause());
console.log("pause 4:", Atomics.pause(4));
let pauseBad = [];
for (const bad of [1.5, NaN, Infinity, "2", {}]) {
  try { Atomics.pause(bad); pauseBad.push("ok"); } catch (e) { pauseBad.push(e.name); }
}
console.log("pause bad:", pauseBad.join(","));

// 5. AsyncDisposableStack & AsyncIterator[Symbol.asyncDispose]
(async () => {
  const alog = [];
  const astack = new AsyncDisposableStack();
  console.log("ads sym same:", AsyncDisposableStack.prototype[Symbol.asyncDispose] === AsyncDisposableStack.prototype.disposeAsync);
  astack.use({ [Symbol.dispose]() { alog.push("sync-1"); } });
  astack.use({ async [Symbol.asyncDispose]() { alog.push("async-2"); } });
  astack.adopt("x", async (v) => { alog.push("adopt-" + v); });
  astack.defer(async () => { alog.push("defer-4"); });
  await astack.disposeAsync();
  console.log("ads disposed:", astack.disposed, alog.join(","));

  const aerr = new AsyncDisposableStack();
  aerr.defer(async () => { throw new Error("a-first"); });
  aerr.defer(async () => { throw new Error("a-second"); });
  try {
    await aerr.disposeAsync();
  } catch (e) {
    console.log("ads suppressed:", e instanceof SuppressedError, e.error.message, e.suppressed.message);
  }

  let asyncClosed = false;
  async function* agen() {
    try { yield 10; yield 20; } finally { asyncClosed = true; }
  }
  const ag = agen();
  await ag.next();
  await ag[Symbol.asyncDispose]();
  console.log("async iter dispose:", asyncClosed);
})();
