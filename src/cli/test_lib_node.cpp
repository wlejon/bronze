#include "cli/test_lib.h"

// node:test, as a CommonJS module. Tests run one after another, whatever
// `concurrency` says.
namespace bronze::cli {

const char* const kTestHostGlobal = "__bronzeTest";

namespace {

const char* const kMock = R"JS("use strict";
if (typeof __bronzeTest !== "object") {
  throw new Error("node:test is there for files that `bronze test` runs");
}
const host = __bronzeTest;
const assert = require("./assert.cjs");
const realSetTimeout = setTimeout, realClearTimeout = clearTimeout;

// ---- mock

class MockFunctionContext {
  #original; #implementation; #times; #once = new Map(); #restore; #calls = [];
  constructor(original, implementation, times, restore) {
    this.#original = original;
    this.#implementation = implementation;
    this.#times = times;
    this.#restore = restore;
  }
  get calls() { return this.#calls.slice(); }
  callCount() { return this.#calls.length; }
  mockImplementation(fn) { this.#implementation = fn; this.#times = Infinity; }
  mockImplementationOnce(fn, onCall = this.#calls.length) { this.#once.set(onCall, fn); }
  resetCalls() { this.#calls = []; }
  restore() {
    this.#implementation = this.#original;
    this.#once.clear();
    if (this.#restore) this.#restore();
  }
  // The proxy's own; not part of the API.
  run(self, args, target) {
    const at = this.#calls.length;
    const fn = this.#once.get(at) ?? (at < this.#times ? this.#implementation : this.#original);
    this.#once.delete(at);
    const call = { arguments: args, error: undefined, result: undefined, stack: new Error(), target, this: self };
    try {
      call.result = target ? Reflect.construct(fn, args, target) : Reflect.apply(fn, self, args);
      if (target) call.this = call.result;
      return call.result;
    } catch (e) {
      call.error = e;
      throw e;
    } finally {
      this.#calls.push(call);
    }
  }
}

function mocked(original, implementation, options, restore) {
  const times = options?.times ?? Infinity;
  const context = new MockFunctionContext(original, implementation, times, restore);
  const proxy = new Proxy(original, {
    apply: (_, self, args) => context.run(self, args, undefined),
    construct: (_, args, target) => context.run(undefined, args, target === proxy ? original : target),
    get: (target, key, receiver) => (key === "mock" ? context : Reflect.get(target, key, receiver)),
  });
  return { proxy, context };
}

// setTimeout, setInterval, setImmediate and Date that move when told to.
class MockTimers {
  #on = false; #now = 0; #next = 1; #queue = []; #saved = [];
  enable(options = {}) {
    if (this.#on) throw new Error("MockTimers is already enabled");
    const apis = options.apis ?? ["setTimeout", "setInterval", "setImmediate", "Date"];
    this.#on = true;
    this.#now = Number(options.now ?? 0);
    const add = (repeats) => (fn, ms = 0, ...args) => {
      const delay = Math.max(1, Number(ms) || 0);
      const id = this.#next++;
      this.#queue.push({ id, at: this.#now + delay, every: repeats ? delay : 0, fn, args });
      return id;
    };
    const drop = (id) => { this.#queue = this.#queue.filter((t) => t.id !== id); };
    const put = (name, value) => {
      const was = Object.getOwnPropertyDescriptor(globalThis, name);
      this.#saved.push([name, was]);
      Object.defineProperty(globalThis, name, { value, writable: true, configurable: true, enumerable: was?.enumerable ?? false });
    };
    for (const api of apis) {
      if (api === "setTimeout") { put("setTimeout", add(false)); put("clearTimeout", drop); }
      else if (api === "setInterval") { put("setInterval", add(true)); put("clearInterval", drop); }
      else if (api === "setImmediate") {
        put("setImmediate", (fn, ...args) => {
          const id = this.#next++;
          this.#queue.push({ id, at: this.#now, every: 0, fn, args });
          return id;
        });
        put("clearImmediate", drop);
      } else if (api === "Date") {
        const Real = Date, now = () => this.#now;
        put("Date", new Proxy(Real, {
          construct: (_, args, target) => Reflect.construct(Real, args.length === 0 ? [now()] : args, target),
          apply: () => new Real(now()).toString(),
          get: (target, key) => (key === "now" ? now : Reflect.get(target, key)),
        }));
      } else throw new TypeError("MockTimers has no " + api);
    }
  }
  tick(ms = 1) {
    if (!this.#on) throw new Error("MockTimers is not enabled");
    this.#to(this.#now + ms);
  }
  runAll() {
    if (!this.#on) throw new Error("MockTimers is not enabled");
    this.#to(this.#queue.reduce((last, t) => Math.max(last, t.at), this.#now));
  }
  setTime(ms) { this.#now = ms; }
  reset() {
    for (const [name, was] of this.#saved.reverse()) {
      if (was) Object.defineProperty(globalThis, name, was); else delete globalThis[name];
    }
    this.#saved = [];
    this.#queue = [];
    this.#on = false;
  }
  #to(end) {
    for (;;) {
      let next;
      for (const t of this.#queue) if (t.at <= end && (!next || t.at < next.at || (t.at === next.at && t.id < next.id))) next = t;
      if (!next) break;
      this.#now = Math.max(this.#now, next.at);
      if (next.every) next.at += next.every; else this.#queue.splice(this.#queue.indexOf(next), 1);
      next.fn(...next.args);
    }
    this.#now = end;
  }
}

class MockTracker {
  #made = [];
  #timers;
  get timers() { return (this.#timers ??= new MockTimers()); }
  fn(original = function () {}, implementation = original, options = {}) {
    if (typeof implementation === "object") { options = implementation; implementation = original; }
    const { proxy, context } = mocked(original, implementation, options);
    this.#made.push(context);
    return proxy;
  }
  method(object, name, implementation, options = {}) {
    if (typeof implementation === "object") { options = implementation; implementation = undefined; }
    let owner = object;
    while (owner && !Object.getOwnPropertyDescriptor(owner, name)) owner = Object.getPrototypeOf(owner);
    const was = owner && Object.getOwnPropertyDescriptor(owner, name);
    const which = options.getter ? "get" : options.setter ? "set" : "value";
    if (!was || typeof was[which] !== "function") throw new TypeError("mock.method: " + String(name) + " is not a method");
    const restore = () => {
      if (owner === object) Object.defineProperty(object, name, was); else delete object[name];
    };
    const { proxy, context } = mocked(was[which], implementation ?? was[which], options, restore);
    Object.defineProperty(object, name, { ...was, configurable: true, [which]: proxy });
    this.#made.push(context);
    return proxy;
  }
  getter(object, name, implementation, options = {}) {
    if (typeof implementation === "object") { options = implementation; implementation = undefined; }
    return this.method(object, name, implementation, { ...options, getter: true });
  }
  setter(object, name, implementation, options = {}) {
    if (typeof implementation === "object") { options = implementation; implementation = undefined; }
    return this.method(object, name, implementation, { ...options, setter: true });
  }
  restoreAll() { for (const c of this.#made.slice().reverse()) c.restore(); }
  reset() {
    this.restoreAll();
    this.#made = [];
    if (this.#timers) this.#timers.reset();
  }
}
const mock = new MockTracker();
)JS";

const char* const kRunner = R"JS(
// ---- tests

const pattern = host.pattern ? new RegExp(host.pattern) : null;
const skipPattern = host.skipPattern ? new RegExp(host.skipPattern) : null;

function makeNode(kind, name, options, fn, parent) {
  return {
    kind, name, options, fn, parent, queue: [], pumping: null, collecting: null, state: "waiting", failed: 0,
    hooks: { before: [], after: [], beforeEach: [], afterEach: [] }, ready: null,
    place: null, settle: null, started: 0, planned: null, asserted: 0, notes: [], skipped: undefined, todo: undefined,
    error: undefined, context: null, abort: null, mock: null,
  };
}
const root = makeNode("suite", "", {}, null, null);
const all = [];
let current = root;  // the suite being described or the test running
let ended = false;

const fullName = (n) => { const out = []; for (; n !== root; n = n.parent) out.unshift(n.name); return out; };

function place() {
  const lines = String(new Error().stack).split("\n");
  for (const line of lines) {
    const m = /(?:\(|at )((?:[A-Za-z]:)?[^():]*):(\d+):(\d+)\)?$/.exec(line.trimEnd());
    if (m && !m[1].replaceAll("\\", "/").includes(host.libFolder)) return { file: m[1], line: +m[2], column: +m[3] };
  }
  return null;
}

function errorOf(e) {
  if (!(e instanceof Error)) return { name: "", message: "thrown: " + assert.textOf(e), stack: "" };
  const out = { name: String(e.name), message: String(e.message), stack: String(e.stack ?? "") };
  if (e.code !== undefined) out.code = String(e.code);
  if (e.difference !== undefined) out.difference = String(e.difference);
  if (e.cause !== undefined) out.cause = errorOf(e.cause);
  const explained = host.explain(e);
  if (explained) out.explained = explained;
  return out;
}

function report(node, type, error) {
  node.state = "done";
  const event = { type, kind: node.kind, name: fullName(node), ms: node.started ? performance.now() - node.started : 0 };
  if (node.place) event.place = node.place;
  if (node.notes.length > 0) event.notes = node.notes;
  if (typeof node.skipped === "string") event.reason = node.skipped;
  if (typeof node.todo === "string") event.reason = node.todo;
  if (error) event.error = errorOf(error.e);
  host.event(JSON.stringify(event));
}

// `fn(...args)`, with a last callback argument when it takes one more than
// that, and not for longer than `ms`.
function runOnce(fn, self, args, ms) {
  return new Promise((resolve, reject) => {
    let timer;
    const done = (settle) => (v) => { if (timer !== undefined) realClearTimeout(timer); settle(v); };
    if (ms !== undefined && ms !== Infinity) {
      timer = realSetTimeout(() => reject(new Error("test timed out after " + ms + "ms")), ms);
    }
    const good = done(resolve), bad = done(reject);
    try {
      if (fn.length > args.length) {
        const answer = Reflect.apply(fn, self, [...args, (e) => (e ? bad(e) : good())]);
        if (answer !== null && typeof answer === "object" && typeof answer.then === "function") {
          bad(new Error("passed a callback but also returned a Promise"));
        }
      } else {
        Promise.resolve(Reflect.apply(fn, self, args)).then(good, bad);
      }
    } catch (e) { bad(e); }
  });
}

const timeoutOf = (node) => {
  for (; node; node = node.parent) if (node.options.timeout !== undefined) return node.options.timeout;
  return undefined;
};
async function runHooks(list, context) {
  for (const h of list) await runOnce(h.fn, context, [context], h.options.timeout);
}
const ready = (node) => (node.ready ??= runHooks(node.hooks.before, node.context));

function isSkipped(node) {
  for (let n = node; n !== root; n = n.parent) if (n.skipped !== undefined) return true;
  return false;
}

// Whether the names asked for, or `only`, leave the test in.
function wanted(node) {
  const names = fullName(node).join(" ");
  if (skipPattern && skipPattern.test(names)) return false;
  if (pattern && !pattern.test(names)) return false;
  if (!host.only) return true;
  for (let n = node; n !== root; n = n.parent) if (n.options.only) return true;
  return false;
}
// A suite runs its hooks only for a test that is wanted.
const anyWanted = (node) => (node.kind === "test" ? wanted(node) : node.queue.some(anyWanted));

// What is in a suite that will not run: its own failure says why.
function drop(node) {
  for (const child of node.queue) { child.state = "done"; drop(child); }
}

function pump(node) {
  return (node.pumping ??= (async () => {
    while (node.queue.length > 0) await run(node.queue.shift());
    node.pumping = null;
  })());
}

async function run(node) {
  if (node.kind === "suite") {
    try { await node.collecting; } catch (e) { node.error = { e }; }
  }
  if (!node.error && node.parent.kind === "suite" && !anyWanted(node)) {
    node.state = "done";
    node.settle();
    return;
  }
  node.state = "running";
  const before = current;
  current = node;
  let error = node.error;
  const attempt = async (work) => { try { await work(); } catch (e) { error ??= { e }; } };
  if (isSkipped(node)) {
    if (node.kind === "suite" && node.queue.length > 0) await pump(node);
    else report(node, "skip");
  } else if (node.kind === "suite") {
    node.started = performance.now();
    if (!error) {
      await attempt(async () => { await ready(node.parent); });
      await attempt(async () => { await ready(node); });
      if (error) for (const child of node.queue) child.error = error;
      await pump(node);
    } else drop(node);
    await attempt(() => runHooks(node.hooks.after, node.context));
    if (error) report(node, "fail", error);
    else node.state = "done";
  } else {
    host.event(JSON.stringify({ type: "begin", name: fullName(node) }));
    node.started = performance.now();
    const above = [];
    for (let n = node.parent; n; n = n.parent) above.unshift(n);
    if (!error) {
      await attempt(async () => {
        await ready(node.parent);
        for (const n of above) await runHooks(n.hooks.beforeEach, node.context);
        await runHooks(node.hooks.before, node.context);
      });
    }
    if (!error && node.fn) {
      await attempt(() => runOnce(node.fn, node.context, [node.context], timeoutOf(node)));
      await pump(node);
    }
    for (const n of above.reverse()) await attempt(() => runHooks(n.hooks.afterEach, node.context));
    await attempt(() => runHooks(node.hooks.after, node.context));
    if (node.mock) node.mock.reset();
    if (node.abort) node.abort.abort();
    if (!error && node.planned !== null && node.planned !== node.asserted) {
      error = { e: new Error("plan expected " + node.planned + " assertions but received " + node.asserted) };
    }
    if (!error && node.failed > 0) error = { e: new Error(node.failed + " of its subtests failed") };
    if (node.skipped !== undefined) report(node, "skip");
    else if (node.todo !== undefined) report(node, "todo", error);
    else {
      if (error) for (let n = node.parent; n; n = n.parent) n.failed++;
      report(node, error ? "fail" : "pass", error);
    }
  }
  current = before;
  node.settle();
}

function contextOf(node) {
  const add = (hook) => (fn, options = {}) => { node.hooks[hook].push({ fn, options }); };
  const context = {
    name: node.name,
    fullName: fullName(node).join(" > "),
    before: add("before"), after: add("after"), beforeEach: add("beforeEach"), afterEach: add("afterEach"),
    diagnostic(text) { node.notes.push(String(text)); },
    get signal() { return (node.abort ??= new AbortController()).signal; },
    get mock() { return (node.mock ??= new MockTracker()); },
  };
  if (node.kind === "suite") return context;
  context.test = (...args) => { node.asserted++; return create("test", args, {}, node); };
  context.skip = (why) => { node.skipped = why ?? true; };
  context.todo = (why) => { node.todo = why ?? true; };
  context.plan = (count) => { node.planned = count; };
  context.runOnly = () => {};
  context.assert = {};
  for (const [name, fn] of Object.entries(assert)) {
    if (typeof fn !== "function" || name === "AssertionError" || name === "strict" || name === "textOf") continue;
    context.assert[name] = (...args) => { node.asserted++; return fn(...args); };
  }
  return context;
}

function create(kind, args, extra, parent) {
  let name, options = {}, fn;
  for (const a of args) {
    if (typeof a === "string" && name === undefined) name = a;
    else if (typeof a === "function") fn = a;
    else if (typeof a === "object" && a !== null) options = a;
  }
  const node = makeNode(kind, name ?? (fn?.name || "<anonymous>"), { ...options, ...extra }, fn, parent);
  const flag = (v) => (v === undefined || v === false ? undefined : v);
  node.skipped = flag(node.options.skip);
  node.todo = flag(node.options.todo);
  node.place = place();
  node.context = contextOf(node);
  const promise = new Promise((resolve) => { node.settle = resolve; });
  all.push(node);
  parent.queue.push(node);
  if (kind === "suite" && fn) {
    const before = current;
    current = node;
    try { node.collecting = Promise.resolve(fn.call(node.context, node.context)); }
    catch (e) { node.error = { e }; }
    current = before;
    if (node.collecting) node.collecting.catch(() => {});
  }
  if (parent === root) queueMicrotask(() => pump(root));
  else if (parent.kind === "test") pump(parent);
  return promise;
}

function entry(kind) {
  const make = (extra) => (...args) => create(kind, args, extra, current);
  const fn = make({});
  fn.skip = make({ skip: true });
  fn.todo = make({ todo: true });
  fn.only = make({ only: true });
  return fn;
}
const hook = (name) => (fn, options = {}) => { current.hooks[name].push({ fn, options }); };

root.context = contextOf(root);
root.settle = () => {};
root.state = "running";

// What the host calls when nothing is left to run: once for the hooks after
// everything, and once to say what never ended.
host.end = () => {
  if (ended) return;
  ended = true;
  runHooks(root.hooks.after, root.context).catch((e) => report(root, "fail", { e }));
};
host.close = () => {
  const stuck = all.filter((n) => n.state === "running");
  for (const node of stuck) {
    if (stuck.some((n) => n.parent === node)) continue;
    report(node, "fail", { e: new Error("it never finished: what it awaits was not settled, and nothing was left to run") });
  }
  for (const node of all) {
    if (node.state === "waiting" && node.kind === "test" && !isSkipped(node) && wanted(node)) {
      report(node, "fail", { e: new Error("it did not run: a test before it never finished") });
    }
  }
};

const test = entry("test");
module.exports = test;
module.exports.test = test;
module.exports.it = test;
module.exports.describe = entry("suite");
module.exports.suite = module.exports.describe;
module.exports.before = hook("before");
module.exports.after = hook("after");
module.exports.beforeEach = hook("beforeEach");
module.exports.afterEach = hook("afterEach");
module.exports.mock = mock;
module.exports.assert = assert;
)JS";

}  // namespace

std::string nodeTestSource() { return std::string(kMock) + kRunner; }

}  // namespace bronze::cli
