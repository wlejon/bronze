const P = 0xfffffffffffffffffffffffffffffffffffffffffffffffffffffffefffffc2fn;
const TWO64_M1 = (1n << 64n) - 1n;
const TWO64 = 1n << 64n;

function cmpAll(a, b) {
  return (a < b ? 1 : 0) |
         ((a <= b ? 1 : 0) << 1) |
         ((a > b ? 1 : 0) << 2) |
         ((a >= b ? 1 : 0) << 3);
}

function runBigIntRel() {
  const vals = [
    -P,
    -(P - 1n),
    -TWO64,
    -TWO64_M1,
    -2n,
    -1n,
    0n,
    1n,
    2n,
    TWO64_M1,
    TWO64,
    P - 1n,
    P,
    P + 0n,
  ];
  let acc = 0;
  for (let r = 0; r < 50; r++) {
    for (let i = 0; i < vals.length; i++) {
      for (let j = 0; j < vals.length; j++) {
        acc = (acc * 31 + cmpAll(vals[i], vals[j])) | 0;
      }
      // Same pointer comparison
      acc = (acc * 17 + cmpAll(vals[i], vals[i])) | 0;
    }
  }
  return acc;
}

function runMixedRel() {
  const mixed = [
    cmpAll(5n, 5),
    cmpAll(5n, 6),
    cmpAll(5n, 4.9),
    cmpAll(-5n, -4.9),
    cmpAll(5n, NaN),
    cmpAll(NaN, 5n),
    cmpAll(5n, Infinity),
    cmpAll(5n, -Infinity),
    cmpAll(123n, "124"),
    cmpAll(123n, "123"),
    cmpAll(123n, "abc"),
  ];
  return mixed.join(",");
}

console.log(runBigIntRel() + "|" + runMixedRel());
