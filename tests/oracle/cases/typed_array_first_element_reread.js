// An element read at a constant index has the address shape of an object header
// read, so a loop that stores to the array at a variable index must still read
// that element again on every turn: through the same view, and through another
// view of the same buffer.

// Pfannkuchen: the permutation's rotation reads perm1[0] again after the copy
// loop and the previous rotation wrote it. The flip count is capped, so that a
// stale read prints instead of hanging.
function pfannkuchen(n) {
  const perm = new Int32Array(n);
  const perm1 = new Int32Array(n);
  const count = new Int32Array(n);
  for (let i = 0; i < n; i++) perm1[i] = i;
  let maxFlips = 0;
  let checksum = 0;
  let permCount = 0;
  let r = n;
  for (;;) {
    while (r !== 1) {
      count[r - 1] = r;
      r = (r - 1) | 0;
    }
    for (let i = 0; i < n; i++) perm[i] = perm1[i];
    let flips = 0;
    let k = perm[0];
    while (k !== 0) {
      let i = 0;
      let j = k;
      while (i < j) {
        const t = perm[i];
        perm[i] = perm[j];
        perm[j] = t;
        i = (i + 1) | 0;
        j = (j - 1) | 0;
      }
      flips = (flips + 1) | 0;
      if (flips > 1000) return 'runaway at permutation ' + permCount;
      k = perm[0];
    }
    if (flips > maxFlips) maxFlips = flips;
    checksum = ((permCount & 1) === 0 ? checksum + flips : checksum - flips) | 0;
    for (;;) {
      if (r === n) return checksum + ' ' + maxFlips + ' ' + permCount;
      const perm0 = perm1[0];
      for (let i = 0; i < r; i++) perm1[i] = perm1[i + 1];
      perm1[r] = perm0;
      count[r] = count[r] - 1;
      if (count[r] > 0) break;
      r = (r + 1) | 0;
    }
    permCount = (permCount + 1) | 0;
  }
}
for (let n = 3; n <= 8; n++) console.log(n, pfannkuchen(n));

// The store goes through `a`, the constant-index read through `b`.
function overlapping(a, b, turns) {
  let sum = 0;
  for (let i = 0; i < turns; i++) {
    a[i & 3] = i;
    sum = (sum + b[0]) | 0;
  }
  return sum;
}
const buffer = new ArrayBuffer(16);
const whole = new Int32Array(buffer);
const same = new Int32Array(buffer);
const tail = new Int32Array(buffer, 8);
const apart = new Int32Array(4);
for (let round = 0; round < 3; round++) {
  console.log(overlapping(whole, same, 20000), overlapping(whole, tail, 20000), overlapping(whole, apart, 20000));
}
