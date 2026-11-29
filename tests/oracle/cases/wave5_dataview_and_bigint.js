// Exercises DataView fast/IC accessors + negative zero / OOB / detached +
// multi-limb BigInt binary ops (0n identity, 1..8 limb add/sub/mul/div/mod/shl/shr/bit).
const buf = new ArrayBuffer(32);
const dv = new DataView(buf, 4, 16);

function fillAndRead(view, rounds) {
  let sum = 0;
  for (let i = 0; i < rounds; ++i) {
    view.setUint32(0, (0x12345678 + i) >>> 0, false);
    view.setUint32(4, (0x9abcdef0 + i) >>> 0, true);
    view.setInt16(8, -((i & 0x7ff) + 1), false);
    view.setFloat64(8, (i & 7) * 0.5, i & 1);
    sum += view.getUint32(-0, false) + view.getUint32(4, 1) + view.getFloat64(8, i & 1);
  }
  return sum;
}
console.log('dv', fillAndRead(dv, 120));

try { dv.getUint32(13); console.log('oob', 'no'); }
catch (e) { console.log('oob', e instanceof RangeError); }

const trBuf = new ArrayBuffer(8);
const trView = new DataView(trBuf);
trBuf.transfer();
try { trView.getUint32(0); console.log('detached', 'no'); }
catch (e) { console.log('detached', e instanceof TypeError); }

// 256-bit (4-limb) and 512-bit (8-limb) modular curve-style BigInt ops.
const P = (1n << 255n) - 19n;
function ecStep(x, y, k) {
  let a = (x * x + 0n) % P;
  let b = (y - 0n) * 3n;
  let c = ((a - b) % P + P) % P;
  if ((k & 1n) === 1n) c = (c ^ x) | 1n;
  const d = c >> 3n;
  const e = ((d + 1n) << 5n) / 7n;
  return (e + (P >> 128n) - (-x)) % P;
}
let rx = 0x123456789abcdef0fedcba9876543210112233445566778899aabbccddeeffn;
let ry = 0xfedcba98765432100123456789abcdef8877665544332211ffeeddccbbaa9988n;
for (let i = 0; i < 120; ++i) {
  const nxt = ecStep(rx, ry, BigInt(i));
  ry = rx;
  rx = nxt;
}
console.log('ec', rx.toString(16), ry.toString(16));

// Multi-limb exact carry propagation & borrow & single/multi-limb division edge cases.
const u512a = (1n << 511n) - 1n;
const u512b = (1n << 510n) + 0x123456789abcdef01122334455667788n;
console.log('add512', (u512a + 1n).toString(16));
console.log('sub512', ((1n << 511n) - 1n - (1n << 256n)).toString(16));
console.log('mul512', (((1n << 256n) - 1n) * ((1n << 256n) - 1n)).toString(16));
console.log('divmod1', (u512a / 3n).toString(16), (u512a % 3n).toString(16));
console.log('divmodN', (u512a / u512b).toString(16), (u512a % u512b).toString(16));
console.log('negDivMod', ((-u512a) / u512b).toString(16), ((-u512a) % u512b).toString(16));
console.log('negZeroMod', ((-5n) % (1n << 300n)).toString(), ((1n << 300n) / (-u512a)).toString());
