// Comprehensive edge-case oracle tests for JSON fast paths, ObjectLiteral PEA,
// returned closure devirtualization + EnvCreate promotion, MemberMethod dispatch,
// Map/Set static CollectionCall + non-interned string collisions, Array.pop, and
// JIT string fast entries.

// 1. JSON.stringify & JSON.parse edge cases
(function testJson() {
  const obj = {
    a: 0,
    negZero: -0,
    nan: NaN,
    inf: Infinity,
    ninf: -Infinity,
    undef: undefined,
    fn: () => 1,
    sym: Symbol("s"),
    arr: [1, undefined, () => 2, Symbol("x"), null, true, false, -0, 1.5],
    esc: "line1\nline2\t\"q\"\\bs\b\f\r\x01",
    surr: "hi\uD83D\uDE00\uD800end",
    utf16Key: { "\u03B1": "\u03B2" },
    empty: {},
    emptyArr: []
  };
  const s = JSON.stringify(obj);
  console.log("json-str:", s);
  const p = JSON.parse(s);
  console.log("json-rt:", JSON.stringify(p) === s);

  // Duplicate keys preserve first-seen key order; __proto__ is an own data prop.
  const dup = JSON.parse('{"b":1,"a":2,"b":3,"__proto__":42}');
  console.log("json-dup:", Object.keys(dup).join(","), dup.b, Object.prototype.hasOwnProperty.call(dup, "__proto__"), dup["__proto__"]);

  // Numeric-index object keys must serialize in ascending numeric order first.
  const numKeys = { x: 1, "2": "two", "0": "zero", a: 2, "10": "ten" };
  console.log("json-numkeys:", JSON.stringify(numKeys));

  // Negative zero preservation on parse.
  const nz = JSON.parse('{"z":-0,"f":-0.0,"big":9007199254740991,"sci":1.5e2}');
  console.log("json-nz:", Object.is(nz.z, -0), Object.is(nz.f, -0), nz.big, nz.sci);

  // Own toJSON & prototype toJSON.
  const custom = { a: 1, toJSON() { return { custom: true }; } };
  console.log("json-tojson:", JSON.stringify({ c: custom }));
  Object.prototype.toJSON = function() { return "proto-hijack"; };
  const hijacked = JSON.stringify({ a: 1 });
  delete Object.prototype.toJSON;
  console.log("json-proto-tojson:", hijacked, JSON.stringify({ a: 1 }));

  // Circular & BigInt errors.
  const cyc = {}; cyc.self = cyc;
  let cycErr = "none";
  try { JSON.stringify(cyc); } catch (e) { cycErr = e.name; }
  let biErr = "none";
  try { JSON.stringify({ x: 1n }); } catch (e) { biErr = e.name; }
  let synErrs = [];
  for (const bad of ["01", "[1,]", '{"a":1,}', '"a\nb"', "+1", ".5", "undefined"]) {
    try { JSON.parse(bad); synErrs.push("ok"); } catch (e) { synErrs.push("err"); }
  }
  console.log("json-errs:", cycErr, biErr, synErrs.join(","));
})();

// 2. ObjectLiteral ShapeHasOwn & PEA + mutation/delete soundness
(function testObjLitPea() {
  function sumUnescaped(n) {
    let s = 0;
    for (let i = 0; i < n; i++) {
      const o = { x: i & 15, y: (i * 3) & 15, z: 2, w: 1 };
      s = (s + o.x + o.y + o.z - o.w) | 0;
    }
    return s;
  }
  function mutateAndDelete(flag) {
    const o = { x: 10, y: 20, w: 30 };
    if (flag) {
      o.w = "changed";
      delete o.y;
    }
    return [o.x, o.y, o.w].join(",");
  }
  console.log("objlit:", sumUnescaped(1000), mutateAndDelete(false), mutateAndDelete(true));
})();

// 3. Returned closure devirtualization, EnvCreate promotion, exit materialization & deopt
(function testClosures() {
  function makeAcc(seed) {
    let acc = seed;
    return function(x) {
      if (typeof x === "string") return acc + ":" + x;
      acc = (acc + ((x * 7) ^ 31)) | 0;
      return acc;
    };
  }
  function runWithEscape(n) {
    const step = makeAcc(0);
    let last = 0;
    for (let i = 0; i < n; i++) last = step(i);
    // Closure escapes after loop: must see the final promoted value of `acc`!
    return [last, step(1), step("ok")].join("|");
  }
  console.log("closure:", runWithEscape(500));
})();

// 4. MemberMethod polymorphic dispatch + 5th unexpected shape deopt
(function testPolyDispatch() {
  class C1 { constructor(r) { this.r = r; } area() { return 3 * this.r * this.r; } }
  class C2 { constructor(w, h) { this.w = w; this.h = h; } area() { return this.w * this.h; } }
  class C3 { constructor(b, h) { this.b = b; this.h = h; } area() { return 0.5 * this.b * this.h; } }
  class C4 { constructor(a, b, c) { this.a = a; this.b = b; this.c = c; } area() { return (this.a + this.b) * this.c; } }
  const arr = [new C1(2), new C2(3, 4), new C3(6, 5), new C4(1, 2, 3)];
  function sumAreas(list) {
    let t = 0;
    for (let r = 0; r < 20; r++) {
      for (let i = 0; i < list.length; i++) t += list[i].area();
    }
    return t;
  }
  const t1 = sumAreas(arr);
  arr.push({ area() { return 100; } });
  const t2 = sumAreas(arr);
  console.log("poly:", t1, t2);
})();

// 5. Map/Set static CollectionCall, non-interned string collisions, SameValueZero, Array.pop
(function testCollectionsAndPop() {
  const m = new Map();
  const keys = [];
  for (let i = 0; i < 200; i++) {
    const k = "dyn_key_" + i;
    keys.push(k);
    m.set(k, i * 2 + 1);
  }
  let mSum = 0;
  for (let i = 0; i < 200; i++) {
    // Construct fresh non-interned equal string keys to force hash-match value compares!
    const fresh = "dyn_" + ("key_" + i);
    mSum += m.get(fresh);
  }
  m.set(-0, "zero");
  m.set(NaN, "nan");
  const s = new Set([1, 2, 3, NaN, -0]);
  console.log("map-set:", mSum, m.get(+0), m.get(NaN), m.has("dyn_key_99"), m.has("nope"), s.has(0), s.has(NaN), s.has(9));

  function pushPopTest(n) {
    const a = [];
    for (let i = 0; i < n; i++) a.push((i * 5) & 255);
    let acc = 0;
    for (let i = 0; i < n; i++) acc = (acc + a[i]) | 0;
    while (a.length > 0) acc = (acc ^ a.pop()) | 0;
    const emptyPop = a.pop();
    const sparse = [10, , 30];
    const p1 = sparse.pop(), p2 = sparse.pop(), p3 = sparse.pop();
    return [acc, String(emptyPop), p1, String(p2), p3].join(",");
  }
  console.log("push-pop:", pushPopTest(300));
})();

// 6. String indexOf / slice / charCodeAt fast entries (Latin-1 + UTF-16 + negatives)
(function testStringFast() {
  const csv = "a=10,b=20,c=,d=300";
  let pos = 0, out = [];
  while (pos < csv.length) {
    let c = csv.indexOf(",", pos);
    if (c < 0) c = csv.length;
    const eq = csv.indexOf("=", pos);
    const val = csv.slice(eq + 1, c);
    out.push(val + ":" + String(val.charCodeAt(0)));
    pos = c + 1;
  }
  const u16 = "αβ,γδ=ε";
  console.log("str-fast:", out.join("|"), csv.slice(-5, -1), u16.indexOf(","), u16.indexOf("="), u16.slice(3, 5));
})();
