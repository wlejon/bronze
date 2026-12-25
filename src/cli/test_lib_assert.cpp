#include "cli/test_lib.h"

// node:assert, as a CommonJS module. In two literals: a compiler need not take
// one longer than 16 KB.
namespace bronze::cli {

namespace {

const char* const kCompare = R"JS("use strict";

const hasOwn = (o, k) => Object.prototype.hasOwnProperty.call(o, k);
const tagOf = (v) => Object.prototype.toString.call(v).slice(8, -1);
const enumerableSymbols = (o) =>
  Object.getOwnPropertySymbols(o).filter((s) => Object.prototype.propertyIsEnumerable.call(o, s));

// ---- values as text, sorted and complete, for messages and their diffs

const kMaxText = 20000;

function keyText(k) {
  if (typeof k === "symbol") return "[" + String(k) + "]";
  return /^[A-Za-z_$][\w$]*$/.test(k) ? k : JSON.stringify(k);
}

function show(v, indent = "", seen = []) {
  switch (typeof v) {
    case "string": return JSON.stringify(v);
    case "bigint": return v + "n";
    case "symbol": return String(v);
    case "number": return Object.is(v, -0) ? "-0" : String(v);
    case "function": return "[" + (/^class\b/.test(Function.prototype.toString.call(v)) ? "class" : "Function") + (v.name ? ": " + v.name : "") + "]";
    case "undefined": case "boolean": return String(v);
  }
  if (v === null) return "null";
  if (seen.includes(v)) return "[Circular]";
  const within = [...seen, v];
  const inner = indent + "  ";
  const tag = tagOf(v);
  if (tag === "Date") return isNaN(v) ? "Invalid Date" : v.toISOString();
  if (tag === "RegExp") return String(v);
  if (v instanceof Number || v instanceof String || v instanceof Boolean) {
    return "[" + tag + ": " + show(v.valueOf()) + "]";
  }
  const lines = [];
  let open = "{", close = "}", prefix = "";
  let keys = Object.keys(v);
  const constructor = Object.getPrototypeOf(v) === null ? null : v.constructor;
  const name = constructor === null ? "[Object: null prototype]" : typeof constructor === "function" ? constructor.name : "";
  if (Array.isArray(v) || (ArrayBuffer.isView(v) && tag !== "DataView")) {
    open = "["; close = "]";
    if (!Array.isArray(v) || name !== "Array") prefix = name + "(" + v.length + ") ";
    for (let i = 0; i < v.length; i++) lines.push(i in v ? show(v[i], inner, within) : "<empty>");
    keys = keys.filter((k) => !(String(k >>> 0) === k && k >>> 0 < v.length));
  } else if (v instanceof Map) {
    prefix = name + "(" + v.size + ") ";
    for (const [k, x] of v) lines.push(show(k, inner, within) + " => " + show(x, inner, within));
  } else if (v instanceof Set) {
    prefix = name + "(" + v.size + ") ";
    for (const x of v) lines.push(show(x, inner, within));
  } else if (v instanceof Error) {
    prefix = "[" + v.name + ": " + v.message + "] ";
    keys = keys.filter((k) => k !== "name" && k !== "message" && k !== "stack");
    if (keys.length === 0) return prefix.trimEnd();
  } else if (name !== "Object" && name !== "") {
    prefix = name + " ";
  }
  for (const k of [...keys.sort(), ...enumerableSymbols(v)]) lines.push(keyText(k) + ": " + show(v[k], inner, within));
  if (lines.length === 0) return prefix + open + close;
  const line = prefix + open + (open === "{" ? " " : "") + lines.join(", ") + (open === "{" ? " " : "") + close;
  if (line.length + indent.length <= 72 && !line.includes("\n")) return line;
  return prefix + open + "\n" + lines.map((l) => inner + l + ",\n").join("") + indent + close;
}

function textOf(v) {
  let text;
  try { text = show(v); } catch (e) { text = "(not shown: " + e + ")"; }
  return text.length > kMaxText ? text.slice(0, kMaxText) + "\n... (" + (text.length - kMaxText) + " more characters)" : text;
}

// Lines of both, `+` only in what there was and `-` only in what was expected.
function difference(actual, expected) {
  const a = textOf(actual).split("\n"), b = textOf(expected).split("\n");
  if (a.length === 1 && b.length === 1) return "  actual:   " + a[0] + "\n  expected: " + b[0];
  let start = 0;
  while (start < a.length && start < b.length && a[start] === b[start]) start++;
  let endA = a.length, endB = b.length;
  while (endA > start && endB > start && a[endA - 1] === b[endB - 1]) { endA--; endB--; }
  const x = a.slice(start, endA), y = b.slice(start, endB);
  const middle = [];
  if (x.length * y.length > 1000000) {
    for (const l of x) middle.push("+ " + l);
    for (const l of y) middle.push("- " + l);
  } else {
    const w = y.length + 1;
    const common = new Uint32Array((x.length + 1) * w);
    for (let i = x.length - 1; i >= 0; i--) {
      for (let j = y.length - 1; j >= 0; j--) {
        common[i * w + j] = x[i] === y[j] ? common[(i + 1) * w + j + 1] + 1
                                          : Math.max(common[(i + 1) * w + j], common[i * w + j + 1]);
      }
    }
    let i = 0, j = 0;
    while (i < x.length || j < y.length) {
      if (i < x.length && j < y.length && x[i] === y[j]) { middle.push("  " + x[i]); i++; j++; }
      else if (j === y.length || (i < x.length && common[(i + 1) * w + j] >= common[i * w + j + 1])) middle.push("+ " + x[i++]);
      else middle.push("- " + y[j++]);
    }
  }
  const out = [...a.slice(0, start).map((l) => "  " + l), ...middle, ...a.slice(endA).map((l) => "  " + l)];
  const shown = [];
  let skipped = 0;
  for (let i = 0; i < out.length; i++) {
    const near = out.slice(Math.max(0, i - 3), i + 4).some((l) => l[0] !== " ");
    if (!near) { skipped++; continue; }
    if (skipped > 0) shown.push("  ... (" + skipped + " lines the same)");
    skipped = 0;
    shown.push(out[i]);
  }
  if (skipped > 0) shown.push("  ... (" + skipped + " lines the same)");
  return "+ actual - expected\n" + shown.join("\n");
}

// ---- deep equality

function sameKeys(a, b) {
  const ka = Object.keys(a), kb = Object.keys(b);
  return ka.length === kb.length && ka.every((k) => hasOwn(b, k)) ? ka : null;
}

const isObject = (v) => typeof v === "object" && v !== null;

function deepEqual(a, b, strict, partial = false, pairs = []) {
  if (strict ? Object.is(a, b) : a == b || (a !== a && b !== b)) return true;
  if (!isObject(a) || !isObject(b)) return false;
  if (strict && !partial && Object.getPrototypeOf(a) !== Object.getPrototypeOf(b)) return false;
  const tag = tagOf(a);
  if (tag !== tagOf(b) || Array.isArray(a) !== Array.isArray(b)) return false;
  if (pairs.some((p) => p[0] === a && p[1] === b)) return true;
  const within = [...pairs, [a, b]];
  const same = (x, y) => deepEqual(x, y, strict, partial, within);

  if (tag === "Date" && !Object.is(a.getTime(), b.getTime())) return false;
  if (tag === "RegExp" && (String(a) !== String(b) || a.lastIndex !== b.lastIndex)) return false;
  if (a instanceof Error || b instanceof Error) {
    if (a.name !== b.name || a.message !== b.message || !same(a.cause, b.cause)) return false;
  }
  if (a instanceof Number || a instanceof String || a instanceof Boolean || a instanceof BigInt || a instanceof Symbol) {
    if (!Object.is(a.valueOf(), b.valueOf())) return false;
  }
  if (a instanceof ArrayBuffer) {
    return a.byteLength === b.byteLength && same(new Uint8Array(a), new Uint8Array(b));
  }
  if (ArrayBuffer.isView(a) && tag !== "DataView") {
    if (a.length !== b.length) return false;
    for (let i = 0; i < a.length; i++) if (strict ? !Object.is(a[i], b[i]) : a[i] != b[i]) return false;
    return true;
  }
  if (a instanceof Set) {
    if (!(b instanceof Set) || (partial ? a.size < b.size : a.size !== b.size)) return false;
    const left = [...a];
    for (const y of b) {
      let i = left.findIndex((x) => Object.is(x, y));
      if (i < 0) i = left.findIndex((x) => same(x, y));
      if (i < 0) return false;
      left.splice(i, 1);
    }
  } else if (a instanceof Map) {
    if (!(b instanceof Map) || (partial ? a.size < b.size : a.size !== b.size)) return false;
    const left = [...a];
    for (const [k, y] of b) {
      let i = left.findIndex((e) => Object.is(e[0], k));
      if (i < 0) i = left.findIndex((e) => same(e[0], k) && same(e[1], y));
      if (i < 0 || !same(left[i][1], y)) return false;
      left.splice(i, 1);
    }
  }
  if (Array.isArray(a) && !partial && a.length !== b.length) return false;
  const keys = partial ? Object.keys(b) : sameKeys(a, b);
  if (keys === null) return false;
  if (partial && !keys.every((k) => hasOwn(a, k))) return false;
  if (!keys.every((k) => same(a[k], b[k]))) return false;
  if (!strict) return true;
  const sa = enumerableSymbols(a), sb = enumerableSymbols(b);
  return (partial || sa.length === sb.length) && sb.every((s) => sa.includes(s) && same(a[s], b[s]));
}
)JS";

const char* const kAssertions = R"JS(
class AssertionError extends Error {
  constructor(options) {
    if (!isObject(options)) throw new TypeError('The "options" argument must be of type object.');
    super(options.message !== undefined ? String(options.message)
                                        : textOf(options.actual) + " " + options.operator + " " + textOf(options.expected));
    this.generatedMessage = options.message === undefined;
    this.code = "ERR_ASSERTION";
    this.actual = options.actual;
    this.expected = options.expected;
    this.operator = options.operator;
  }
  get name() { return "AssertionError"; }
}

function fail_(message, generated, actual, expected, operator) {
  if (message instanceof Error) throw message;
  const e = new AssertionError({ message: message === undefined ? generated : message, actual, expected, operator });
  e.generatedMessage = message === undefined;
  if (message !== undefined && operator !== "fail" && operator !== "==") e.difference = generated;
  throw e;
}

function need(count, args) {
  if (args.length < count) throw new TypeError("This assertion needs " + count + " arguments, and was given " + args.length + ".");
}

function assert(value, message) {
  if (arguments.length === 0) fail_(undefined, "No value argument passed to `assert.ok()`", undefined, true, "==");
  if (!value) fail_(message, "Expected a truthy value, and got " + textOf(value), value, true, "==");
}
function ok(value, message) {
  if (arguments.length === 0) fail_(undefined, "No value argument passed to `assert.ok()`", undefined, true, "==");
  if (!value) fail_(message, "Expected a truthy value, and got " + textOf(value), value, true, "==");
}

function fail(message) { fail_(message, "Failed", undefined, undefined, "fail"); }

function comparison(operator, holds, says) {
  return function (actual, expected, message) {
    need(2, arguments);
    if (!holds(actual, expected)) fail_(message, says(actual, expected), actual, expected, operator);
  };
}
const differ = (what) => (a, b) => {
  const text = difference(a, b);
  return "Expected values to be " + what + ":\n\n" + text +
         (textOf(a) === textOf(b) && isObject(a) && isObject(b)
            ? "\n\nThey print the same, and are different objects or have different prototypes" : "") + "\n";
};
const alike = (what) => (a) => "Expected values not to be " + what + ", and both are:\n\n" + textOf(a) + "\n";

const equal = comparison("==", (a, b) => a == b || (a !== a && b !== b), differ("loosely equal"));
const notEqual = comparison("!=", (a, b) => !(a == b || (a !== a && b !== b)), alike("loosely equal"));
const strictEqual = comparison("strictEqual", Object.is, differ("strictly equal"));
const notStrictEqual = comparison("notStrictEqual", (a, b) => !Object.is(a, b), alike("strictly equal"));
const looseDeepEqual = comparison("deepEqual", (a, b) => deepEqual(a, b, false), differ("loosely deep-equal"));
const notDeepEqual = comparison("notDeepEqual", (a, b) => !deepEqual(a, b, false), alike("loosely deep-equal"));
const deepStrictEqual = comparison("deepStrictEqual", (a, b) => deepEqual(a, b, true), differ("strictly deep-equal"));
const notDeepStrictEqual = comparison("notDeepStrictEqual", (a, b) => !deepEqual(a, b, true), alike("strictly deep-equal"));
const partialDeepStrictEqual = comparison("partialDeepStrictEqual", (a, b) => deepEqual(a, b, true, true),
                                          differ("partially and strictly deep-equal"));

function match(text, pattern, message) {
  if (tagOf(pattern) !== "RegExp") throw new TypeError('The "regexp" argument must be a RegExp.');
  if (typeof text !== "string" || !pattern.test(text)) {
    fail_(message, "The input did not match " + pattern + ". Input:\n\n" + textOf(text) + "\n", text, pattern, "match");
  }
}
function doesNotMatch(text, pattern, message) {
  if (tagOf(pattern) !== "RegExp") throw new TypeError('The "regexp" argument must be a RegExp.');
  if (typeof text !== "string" || pattern.test(text)) {
    fail_(message, "The input was expected not to match " + pattern + ". Input:\n\n" + textOf(text) + "\n", text, pattern, "doesNotMatch");
  }
}

function ifError(value) {
  if (value === null || value === undefined) return;
  fail_(undefined, "ifError got unwanted exception: " + (value instanceof Error ? value.message : textOf(value)), value, null, "ifError");
}

// ---- what is thrown

// `expected` is a class, a RegExp, a function that says so, or an object whose
// properties the error has.
function checkThrown(error, expected, message, operator) {
  if (expected === undefined) return;
  const wrong = (says) => fail_(message, says, error, expected, operator);
  if (tagOf(expected) === "RegExp") {
    if (!expected.test(String(error))) wrong("The error did not match " + expected + ". Error:\n\n" + textOf(error) + "\n");
    return;
  }
  if (typeof expected === "function") {
    if (expected.prototype !== undefined && error instanceof expected) return;
    if (expected === Error || Error.isPrototypeOf(expected)) {
      wrong("The error is expected to be an instance of " + expected.name + ", and is " + textOf(error));
    }
    const answer = Reflect.apply(expected, {}, [error]);
    if (answer !== true) wrong("The validation function is expected to return true, and returned " + textOf(answer) + ". Error:\n\n" + textOf(error) + "\n");
    return;
  }
  if (!isObject(expected)) throw new TypeError('The "error" argument must be a function, an Error, a RegExp or an object.');
  const keys = Object.keys(expected);
  if (expected instanceof Error) keys.push("name", "message");
  if (keys.length === 0) throw new TypeError("The error object may not be empty.");
  for (const k of keys) {
    if (isObject(error) && tagOf(expected[k]) === "RegExp" && typeof error[k] === "string" && expected[k].test(error[k])) continue;
    if (isObject(error) && k in error && deepEqual(error[k], expected[k], true)) continue;
    const pick = (o) => Object.fromEntries(keys.filter((x) => isObject(o) && x in o).map((x) => [x, o[x]]));
    wrong("Expected the error to have these properties:\n\n" + difference(pick(error), pick(expected)) + "\n");
  }
}

function missing(expected, message, operator, what) {
  const name = typeof expected === "function" && expected.name ? " (" + expected.name + ")" : "";
  fail_(message, "Missing expected " + what + name + ".", undefined, expected, operator);
}

function split(expected, message) {
  return typeof expected === "string" ? [undefined, expected] : [expected, message];
}

function throws(fn, expected, message) {
  if (typeof fn !== "function") throw new TypeError('The "fn" argument must be of type function.');
  [expected, message] = split(expected, message);
  let error;
  try { fn(); } catch (e) { error = { e }; }
  if (error === undefined) missing(expected, message, "throws", "exception");
  checkThrown(error.e, expected, message, "throws");
}
function doesNotThrow(fn, expected, message) {
  if (typeof fn !== "function") throw new TypeError('The "fn" argument must be of type function.');
  [expected, message] = split(expected, message);
  try { fn(); } catch (e) {
    fail_(message, "Got unwanted exception.\nActual message: " + textOf(e instanceof Error ? e.message : e), e, expected, "doesNotThrow");
  }
}

function started(work) {
  const p = typeof work === "function" ? work() : work;
  if (!isObject(p) || typeof p.then !== "function") {
    throw new TypeError('The "promiseFn" argument must be a promise, or a function that returns one.');
  }
  return p;
}
async function rejects(work, expected, message) {
  [expected, message] = split(expected, message);
  let error;
  const p = started(work);
  try { await p; } catch (e) { error = { e }; }
  if (error === undefined) missing(expected, message, "rejects", "rejection");
  checkThrown(error.e, expected, message, "rejects");
}
async function doesNotReject(work, expected, message) {
  [expected, message] = split(expected, message);
  const p = started(work);
  try { await p; } catch (e) {
    fail_(message, "Got unwanted rejection.\nActual message: " + textOf(e instanceof Error ? e.message : e), e, expected, "doesNotReject");
  }
}

const common = {
  AssertionError, ok, fail, strictEqual, notStrictEqual, deepStrictEqual, notDeepStrictEqual,
  partialDeepStrictEqual, match, doesNotMatch, ifError, throws, doesNotThrow, rejects, doesNotReject,
};
function strict(value, message) {
  if (arguments.length === 0) ok();
  ok(value, message);
}
Object.assign(assert, common, { equal, notEqual, deepEqual: looseDeepEqual, notDeepEqual });
Object.assign(strict, common, {
  equal: strictEqual, notEqual: notStrictEqual, deepEqual: deepStrictEqual, notDeepEqual: notDeepStrictEqual,
});
assert.strict = strict;
strict.strict = strict;
// For node:test beside this file, which has no other way to the same text.
Object.defineProperty(assert, "textOf", { value: textOf, enumerable: false });
)JS";

// The names an `import { … }` finds, spelt where a scan of the text sees them.
const char* const kExports = R"JS(
module.exports.AssertionError = module.exports.AssertionError;
module.exports.ok = module.exports.ok;
module.exports.fail = module.exports.fail;
module.exports.equal = module.exports.equal;
module.exports.notEqual = module.exports.notEqual;
module.exports.strictEqual = module.exports.strictEqual;
module.exports.notStrictEqual = module.exports.notStrictEqual;
module.exports.deepEqual = module.exports.deepEqual;
module.exports.notDeepEqual = module.exports.notDeepEqual;
module.exports.deepStrictEqual = module.exports.deepStrictEqual;
module.exports.notDeepStrictEqual = module.exports.notDeepStrictEqual;
module.exports.partialDeepStrictEqual = module.exports.partialDeepStrictEqual;
module.exports.match = module.exports.match;
module.exports.doesNotMatch = module.exports.doesNotMatch;
module.exports.ifError = module.exports.ifError;
module.exports.throws = module.exports.throws;
module.exports.doesNotThrow = module.exports.doesNotThrow;
module.exports.rejects = module.exports.rejects;
module.exports.doesNotReject = module.exports.doesNotReject;
module.exports.strict = module.exports.strict;
)JS";

}  // namespace

std::string nodeAssertSource() {
    return std::string(kCompare) + kAssertions + "module.exports = assert;\n" + kExports;
}

// `node:assert/strict`, beside the file of the source above.
std::string nodeAssertStrictSource() {
    return std::string("\"use strict\";\nmodule.exports = require(\"./assert.cjs\").strict;\n") + kExports;
}

}  // namespace bronze::cli
