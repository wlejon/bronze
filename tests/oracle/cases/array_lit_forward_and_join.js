// ArrayLiteral constant-index forwarding + IsDenseArray folding + Ctor.prototype + fast arrayJoin
class Util {
  static transform(m1, m2) {
    return [
      m1[0] * m2[0] + m1[2] * m2[1],
      m1[1] * m2[0] + m1[3] * m2[1],
      m1[0] * m2[2] + m1[2] * m2[3],
      m1[1] * m2[2] + m1[3] * m2[3],
      m1[0] * m2[4] + m1[2] * m2[5] + m1[4],
      m1[1] * m2[4] + m1[3] * m2[5] + m1[5],
    ];
  }
}

function chainTransform(ctm, tm, fs, hs, tr) {
  const tsm = [fs * hs, 0, 0, fs, 0, tr];
  return Util.transform(ctm, Util.transform(tm, tsm));
}

const ctm = [1, 0, 0, 1, 10, 20];
const tm = [2, 0.5, -0.5, 2, 3, 4];
let acc = 0;
for (let i = 0; i < 1000; i++) {
  const out = chainTransform(ctm, tm, 12 + (i & 3), 1.0, (i & 7) * 0.5);
  acc += out[0] + out[1] + out[4] + out[5];
}
console.log("transform:", Math.round(acc));

// Function.prototype inline read (ordinary, arrow, bound, reassigned)
function Foo() {}
Foo.prototype.tag = "ok";
const arrow = () => 1;
console.log("proto:", Foo.prototype.tag, arrow.prototype === undefined);

// Fast string-array join (Latin-1, empty, single, null/undefined/holes, UTF-16, custom sep)
console.log("j0:", [].join(","));
console.log("j1:", ["solo"].join(","));
console.log("j1n:", [null].join(","));
console.log("j2:", ["a", "b", "c", "d"].join(""));
console.log("j3:", ["line1", "line2", null, undefined, "line5"].join("|"));
const sparse = ["x", , "z"];
console.log("j4:", sparse.join("-"));
console.log("j5:", ["caf\u00e9", "\u2603", "hi"].join(" "));
console.log("j6:", ["a", 123, true, "b"].join(","));
