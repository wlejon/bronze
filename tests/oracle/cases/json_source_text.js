// JSON.parse's errors, the source text its reviver is handed, JSON.rawJSON,
// and what JSON.stringify makes of Number, String and BigInt objects.
const run = (label, f) => {
  try {
    console.log(label, f());
  } catch (e) {
    console.log(label, e.name, e instanceof SyntaxError, e instanceof TypeError);
  }
};

for (const text of ["", " ", "{", "[1,]", "01", "1 2", "'a'", '"\u0001"', "\u000b1", "undefined", '{"a":1,}']) {
  run("bad " + JSON.stringify(text), () => JSON.parse(text));
}

const sources = (text, change) => {
  const seen = [];
  const result = JSON.parse(text, function (key, value, context) {
    seen.push(`${key}=${"source" in context ? context.source : "-"}`);
    if (change) return change.call(this, key, value, context);
    return value;
  });
  return seen.join(" ") + " | " + JSON.stringify(result);
};
run("primitives", () => sources('[1.0, -0, 1e3, "a\\u0062", true , null, [], {}]'));
run("whole", () => sources(" 12.50 "));
run("wide", () => sources('{"\u4e00": "\u4e8c", "\\u0061": 9007199254740993, "k": {"1": 1.50}}'));
run("repeated key", () => sources('{"a": 1.0, "b": 2.0, "a": 3.0}'));
run("bigint", () => JSON.parse('{"id": 9007199254740993}', (k, v, { source }) => (typeof v === "number" ? BigInt(source) : v)).id);
run("replaced ahead", () => sources("[1.0, 2.0, 3.0]", function (k, v) { if (k === "0") this[1] = 5; return v; }));
run("replaced by an array", () => sources("[1.0, 2.0]", function (k, v) { if (k === "0") this[1] = [7]; return v; }));
run("grown ahead", () => sources('{"p": 1.0, "q": {}}', function (k, v) { if (k === "p") this.q.more = "x"; return v; }));
run("dropped", () => sources('{"a": 1.0, "b": [2.0, 3.0]}', (k, v) => (v === 1 || v === 3 ? undefined : v)));
run("frozen ahead", () => sources("[1.0, 2.0]", function (k, v) {
  if (k === "0") Object.defineProperty(this, "1", { configurable: false });
  return k === "1" ? 22 : v;
}));
run("setter", () => {
  let hits = 0;
  const made = JSON.parse('{"a": 1, "b": 2}', function (k, v) {
    if (k === "a") Object.defineProperty(this, "b", { configurable: true, enumerable: true, get: () => 4, set() { hits++; } });
    return v;
  });
  return `${hits} ${made.b} ${"value" in Object.getOwnPropertyDescriptor(made, "b")}`;
});
run("proxy", () => {
  const log = [];
  JSON.parse("[0, 0]", function (k, v) {
    if (k === "0" && v === 0) {
      this[1] = new Proxy([8, 9], {
        get(t, p) { log.push("get " + String(p)); return Reflect.get(t, p); },
        defineProperty(t, p, d) { log.push("define " + String(p)); return Reflect.defineProperty(t, p, d); },
      });
    }
    return v;
  });
  return log.join();
});
run("revoked", () => {
  const { proxy, revoke } = Proxy.revocable([], {});
  revoke();
  return JSON.parse("[0, 0]", function (k, v) { if (k === "0") this[1] = proxy; return v; });
});
run("many", () => {
  const rows = Array.from({ length: 400 }, (_, i) => `{"i": ${i}.0, "s": "row ${i}"}`);
  let total = 0;
  JSON.parse(`[${rows}]`, (k, v, { source }) => { if (k === "i") total += source.length; return v; });
  return total;
});

const raw = JSON.rawJSON("9007199254740993");
run("raw", () => JSON.stringify({ id: raw, list: [raw, JSON.rawJSON('"\\u0061"')] }));
run("raw shape", () => [Object.isFrozen(raw), Object.getPrototypeOf(raw), Reflect.ownKeys(raw).join(), JSON.isRawJSON(raw)].join());
run("not raw", () => {
  const forged = Object.freeze(Object.assign(Object.create(null), { rawJSON: "1" }));
  return [JSON.isRawJSON(forged), JSON.stringify(forged), JSON.isRawJSON({}), JSON.isRawJSON()].join();
});
for (const text of [undefined, "", " 1", "1\n", "{}", "[]", "x", Symbol("s")]) {
  run("raw " + String(text), () => JSON.rawJSON(text));
}

const number = Object.assign(new Number(3), { toString: () => "7", valueOf: () => 2 });
const string = Object.assign(new String("s"), { toString: () => "text", valueOf: () => fail() });
run("wrappers", () => JSON.stringify([number, string, Object.assign(new Boolean(false), { valueOf: () => 9 })]));
run("wrappers list", () => JSON.stringify({ 7: 1, 3: 2, text: 3, s: 4 }, [number, string, new Boolean(true)]));
run("wrapper space", () => JSON.stringify([1], null, number) + JSON.stringify([1], null, string));
run("list proxy", () => JSON.stringify({ a: 1, b: { a: 2, b: 3 } }, new Proxy(["b"], {})));
run("list getter", () => JSON.stringify({ a: 1 }, Object.defineProperty([], "0", { get() { throw new TypeError("read"); } })));
run("bigint value", () => JSON.stringify({ a: 1n }));
run("bigint replaced", () => JSON.stringify({ a: 1n }, (k, v) => (typeof v === "bigint" ? JSON.rawJSON(String(v)) : v)));
