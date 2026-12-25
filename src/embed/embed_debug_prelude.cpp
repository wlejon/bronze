#include "embed/embed_debug_state.h"

// What instrumented code calls (modules/instrument.h), as a script. It is
// itself compiled without checks, and takes what it needs of the builtins
// before a program can replace them.
//
// `flags` has one byte per site of the process: whether something wants to
// know when it is reached. `control[0]` is the same for every site at once, on
// this thread; `control[1]` is the exception mode. `native` is told of the
// rest (HelperEvent).
//
// A frame is `{ site, scope, prev, caller, callerSite, chain, state }`. `prev`
// is the frame running below it and stays when it has left. A coroutine also
// keeps the frame that called it, which is what its stack goes on with once it
// is resumed from a job; `chain` bounds how far back that reaches.
namespace bronze::embed::debug {

const char* const kHelperSource = R"JS((function (flags, control, native) {
"use strict";
const ownKeys = Reflect.ownKeys, getOwn = Reflect.getOwnPropertyDescriptor;
const define = Reflect.defineProperty, getPrototype = Reflect.getPrototypeOf;
const create = Object.create, same = Object.is, text = String;
const has = Reflect.has, unscopables = Symbol.unscopables;
const mapEntries = Map.prototype.entries, setValues = Set.prototype.values;
const reported = new WeakSet(), watchedGetters = new WeakSet();
const kRunning = 0, kSuspended = 1, kLeft = 2;
let top = null, lastThrown, hasLast = false;

function link(f) {
  for (let g = top; g !== null; g = g.prev) {
    if (g === f) { top = f; return; }
  }
  f.prev = top;
  top = f;
}

function unlink(f) {
  if (top === f) { top = f.prev; return; }
  for (let g = top; g !== null; g = g.prev) {
    if (g === f) { top = f.prev; return; }
  }
}

function report(event, f, e) {
  const object = (typeof e === "object" && e !== null) || typeof e === "function";
  if (object ? reported.has(e) : hasLast && same(lastThrown, e)) return;
  if (native(event, f, f.site, e) !== true) return;
  if (object) reported.add(e);
  else { hasLast = true; lastThrown = e; }
}

return {
  enter(site, coroutine) {
    const prev = top;
    const f = { site, scope: null, prev, caller: null, callerSite: 0,
                chain: prev === null ? 0 : prev.chain, state: kRunning };
    if (coroutine === 1 && prev !== null && prev.chain < 64) {
      f.caller = prev;
      f.callerSite = prev.site;
      f.chain = prev.chain + 1;
    }
    top = f;
    return f;
  },
  at(f, site, scope) {
    if (top !== f) link(f);
    f.site = site;
    f.scope = scope;
    if ((flags[site] | control[0]) !== 0) native(0, f, site);
  },
  leave(f) {
    unlink(f);
    f.state = kLeft;
    if (top === null) { hasLast = false; lastThrown = undefined; }
    if (control[0] !== 0) native(3, f, f.site);
  },
  suspend(f, v) {
    unlink(f);
    f.prev = null;
    f.state = kSuspended;
    return v;
  },
  resume(f, v) {
    if (top !== f) link(f);
    f.state = kRunning;
    return v;
  },
  threw(f, e) {
    if (top !== f) link(f);
    f.state = kRunning;
    if (control[1] !== 0) report(1, f, e);
    return e;
  },
  caught(f, e) {
    if (top !== f) link(f);
    f.state = kRunning;
    if (control[1] !== 0) report(2, f, e);
    hasLast = false;
    lastThrown = undefined;
  },

  top() { return top; },
  setTop(f) { top = f === undefined ? null : f; },
  // [frame, site, waiting, …], innermost first.
  stack(limit) {
    const out = [];
    let f = top, waiting = false;
    let site = f === null ? 0 : f.site;
    while (f !== null && out.length < limit * 3) {
      out.push(f, site, waiting);
      if (!waiting && f.prev !== null) {
        f = f.prev;
        site = f.site;
      } else {
        const c = f.caller;
        if (c === null) break;
        site = c.state === kSuspended ? c.site : f.callerSite;
        waiting = true;
        f = c;
      }
    }
    return out;
  },
  // The frame a step goes on in when `f` has left.
  after(f) {
    if (f.prev !== null) return f.prev;
    return f.caller !== null && f.caller.state === kSuspended ? f.caller : null;
  },
  // An object whose properties are the names of a scope closure and of those
  // around it: `bindings` is [name, depth, index, constant, withs, …], `withs`
  // the depths of the `with` objects a name is looked for in first. A name of
  // no scope, which only such an object can have, has depth -1.
  scope(closure, bindings) {
    const out = create(null);
    const at = (depth) => {
      let c = closure;
      for (let k = 0; k < depth; k++) c = c(-2);
      return c;
    };
    for (let i = 0; i < bindings.length; i += 5) {
      const name = bindings[i], depth = bindings[i + 1], index = bindings[i + 2], constant = bindings[i + 3];
      const withs = bindings[i + 4];
      const holder = () => {
        for (let k = 0; k < withs.length; k++) {
          const object = at(withs[k])(-3);
          if (!has(object, name)) continue;
          const hidden = object[unscopables];
          if (typeof hidden !== "object" || hidden === null || !hidden[name]) return object;
        }
        return null;
      };
      define(out, name, {
        enumerable: true,
        configurable: true,
        get() {
          const object = holder();
          if (object !== null) return object[name];
          if (depth >= 0) return at(depth)(index, false);
          if (!has(globalThis, name)) throw new ReferenceError(name + " is not defined");
          return globalThis[name];
        },
        set(v) {
          const object = holder();
          if (object !== null) object[name] = v;
          else if (depth < 0) globalThis[name] = v;
          else if (constant) throw new TypeError("Assignment to constant variable '" + name + "'.");
          else at(depth)(index, true, v);
        },
      });
    }
    return out;
  },
  // [name, value, kind, …]; kind: 1 an accessor (value its getter), 2 not
  // enumerable.
  properties(object, limit) {
    const out = [];
    const add = (name, value, kind) => { out.push(name, value, kind); };
    let count = 0;
    if (object instanceof Map) {
      try {
        for (const pair of mapEntries.call(object)) {
          if (++count > limit) break;
          add(typeof pair[0] === "string" ? JSON.stringify(pair[0]) : text(pair[0]), pair[1], 0);
        }
      } catch {}
    } else if (object instanceof Set) {
      try {
        for (const value of setValues.call(object)) {
          if (++count > limit) break;
          add(text(count - 1), value, 0);
        }
      } catch {}
    }
    for (const key of ownKeys(object)) {
      if (++count > limit) break;
      const d = getOwn(object, key);
      if (d === undefined) continue;
      const hidden = d.enumerable ? 0 : 2;
      if ("value" in d) add(text(key), d.value, hidden);
      else if (d.get !== undefined && watchedGetters.has(d.get)) add(text(key), d.get(), hidden);
      else add(text(key), d.get, hidden | 1);
    }
    const prototype = getPrototype(object);
    if (prototype !== null) add("[[Prototype]]", prototype, 2);
    return out;
  },
  // Puts an accessor in the property's place. Returns what puts it back, or
  // null when it cannot be watched.
  watch(object, key, id) {
    const d = getOwn(object, key);
    if (d === undefined || !("value" in d) || !d.configurable || !d.writable) return null;
    let value = d.value;
    const get = () => value;
    const accessor = {
      configurable: true,
      enumerable: d.enumerable,
      get,
      set(v) {
        if (this !== object) {
          define(this, key, { value: v, writable: true, enumerable: true, configurable: true });
          return;
        }
        const old = value;
        value = v;
        native(4, top, top === null ? 0 : top.site, v, old, id);
      },
    };
    if (!define(object, key, accessor)) return null;
    watchedGetters.add(get);
    return () => {
      const now = getOwn(object, key);
      if (now !== undefined && now.get === get) {
        define(object, key, { value, writable: true, enumerable: d.enumerable, configurable: true });
      }
    };
  },
};
}))JS";

}  // namespace bronze::embed::debug
