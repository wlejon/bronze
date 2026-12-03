// Regression test for Wave 131-132 PGO optimizations:
// 1. Boolean stores (literal & dynamic) into integer/float TypedArrays.
// 2. Prototype method calls on open dictionary receivers (`{dict}`) and
//    `Object.create(this)` cloned receivers.
// 3. `in` operator on plain, inherited, and mutated prototype chains.
// 4. Empty-string and non-empty-string `+` / `+=` fast paths.

class Tile {
  constructor() {
    this.opaque = new Uint8Array(8);
    this.f32 = new Float32Array(4);
  }
  setScanline(idx, flag, dynVal) {
    this.opaque[idx] = false;
    this.opaque[(idx + 1) & 7] = true;
    this.opaque[(idx + 2) & 7] = flag;
    this.opaque[(idx + 3) & 7] = dynVal;
    this.f32[idx & 3] = flag;
  }
}

const tile = new Tile();
for (let i = 0; i < 2000; i++) {
  tile.setScanline(i & 7, (i & 1) === 0, (i & 2) === 0 ? 7 : false);
}
console.log("tile:", Array.from(tile.opaque).join(","), Array.from(tile.f32).join(","));

// Open dictionary receiver + prototype method call (MemberPublish on {dict})
class DictHolder {
  constructor(n) {
    this.val = n;
    this.temp = 1;
    delete this.temp; // force open dictionary mode
  }
  fetch(k) {
    return this.val + k;
  }
}

function callFetch(h, k) {
  return h.fetch(k);
}
let fetchSum = 0;
const dh = new DictHolder(10);
for (let i = 0; i < 1500; i++) {
  fetchSum += callFetch(dh, i & 7);
}
// Mutate dictionary structurally to verify shape detachment invalidates cell
dh.fetch = function(k) { return this.val * 2 + k; };
fetchSum += callFetch(dh, 5);
console.log("dict_fetch:", fetchSum);

// Object.create(this) shape churn on prototype method calls
class State {
  constructor(x) { this.x = x; }
  bump(d) { this.x += d; }
  clone() { return Object.create(this); }
}
let st = new State(0);
let stSum = 0;
for (let i = 0; i < 300; i++) {
  st.bump(1);
  if ((i % 3) === 0) st = st.clone();
  stSum += st.x;
}
console.log("clone_churn:", stSum);

// `in` operator memo + prototype mutation invalidation
function getArg(obj, key, defVal) {
  if (key in obj) return obj[key];
  return defVal;
}
const proto = { inherited: 42 };
const objA = Object.create(proto);
objA.present = 7;
let inSum = 0;
for (let i = 0; i < 500; i++) {
  inSum += getArg(objA, "present", -1);
  inSum += getArg(objA, "inherited", -1);
  inSum += getArg(objA, "missing", 3);
}
proto.missing = 100;
inSum += getArg(objA, "missing", 3);
console.log("in_memo:", inSum);

// Empty-string and non-empty string concat fast path
let acc = "";
const chars = ["a", "b", "c", "d", ""];
for (let i = 0; i < 500; i++) {
  let s = "";
  s += chars[i % 5];
  s += "";
  if ((i & 7) === 0) s += "!";
  if (i < 12) acc += s;
}
console.log("str_cat:", acc);

// Wave 132b: arguments.length === 3 counted-arguments direct call & inlining
function getArgCounted(aArgs, aName, aDefaultValue) {
  if (aName in aArgs) return aArgs[aName];
  if (arguments.length === 3) return aDefaultValue;
  throw new Error("missing " + aName);
}
let argCountSum = 0;
for (let i = 0; i < 400; i++) {
  argCountSum += getArgCounted({ a: i, b: 2 }, "a", 0);
  argCountSum += getArgCounted({ a: 1 }, "z", 5);
  argCountSum += getArgCounted({ x: 3 }, "x");
}
console.log("counted_args:", argCountSum);

// Wave 132b: prototype demoted to dictionary (`used_as_prototype && dict`)
class BaseEval {}
BaseEval.opMap = { a: 1, b: 2 };
BaseEval.tmp = 1;
delete BaseEval.tmp; // demote BaseEval (a prototype of SubEval) to open dict
class SubEval extends BaseEval {}
let opSum = 0;
for (let i = 0; i < 500; i++) {
  opSum += BaseEval.opMap.a + SubEval.opMap.b;
}
BaseEval.opMap = { a: 10, b: 20 };
opSum += BaseEval.opMap.a + SubEval.opMap.b;
console.log("proto_dict:", opSum);

// Wave 132b: 1-callee MethodProto returning fresh ArrayLiteral (sunk/scalar-replaced)
class MatUtil {
  static transform(m1, m2) {
    return [
      m1[0] * m2[0] + m1[2] * m2[1],
      m1[1] * m2[0] + m1[3] * m2[1],
      m1[0] * m2[2] + m1[2] * m2[3],
      m1[1] * m2[2] + m1[3] * m2[3],
    ];
  }
}
MatUtil.tmp = 1;
delete MatUtil.tmp;
let matSum = 0;
const mA = [1, 0, 0, 1];
const mB = [2, 1, -1, 3];
for (let i = 0; i < 500; i++) {
  const t = MatUtil.transform(MatUtil.transform(mA, mB), mB);
  matSum += t[0] + t[3];
}
console.log("mat_util:", matSum);

// Wave 132b: cached `for (const k of Object.keys(obj))` + monkey-patch fallback
const nodes = [
  { type: "Id", name: "a", start: 0 },
  { type: "Lit", value: 1, raw: "1" },
  { type: "Id", name: "b", start: 2 },
];
let keyLenSum = 0;
for (let r = 0; r < 200; r++) {
  for (const n of nodes) {
    for (const k of Object.keys(n)) {
      keyLenSum += k.length;
    }
  }
}
const origKeys = Object.keys;
let patchedSeen = "";
((Object) => {
  for (const k of Object.keys({ x: 1, y: 2 })) patchedSeen += k;
})({ keys(o) { return ["patched_" + origKeys(o).length]; } });
console.log("obj_keys_for_of:", keyLenSum, patchedSeen);
