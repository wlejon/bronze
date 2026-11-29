"use strict";

// Tests DataView readRawBytes / writeRawBytes for 1, 2, 4, 8-byte widths in both
// little-endian and big-endian (unaligned offsets included), plus 4-limb BigInt Add/Sub.

function testDataView() {
  const buf = new ArrayBuffer(32);
  const dv = new DataView(buf);
  for (let r = 0; r < 40; r++) {
    const le = (r & 1) !== 0;
    dv.setInt8(1, -42 + (r & 7));
    dv.setUint8(2, 200 + (r & 15));
    dv.setInt16(3, -12345 + r, le);
    dv.setUint16(5, 54321 - r, le);
    dv.setInt32(7, (0x12345678 + r * 997) | 0, le);
    dv.setUint32(11, (0xdeadbeef ^ (r * 0x1010101)) >>> 0, le);
    dv.setFloat32(15, 1.5 + r * 0.25, le);
    dv.setFloat64(19, -987654.321 + r * 0.125, le);
  }
  const out = [
    dv.getInt8(1),
    dv.getUint8(2),
    dv.getInt16(3, true),
    dv.getInt16(3, false),
    dv.getUint16(5, true),
    dv.getInt32(7, true),
    dv.getUint32(11, false),
    dv.getFloat32(15, true),
    dv.getFloat64(19, true),
  ];
  dv.setBigInt64(0, -0x0123456789abcdefn, true);
  dv.setBigUint64(8, 0xfedcba9876543210n, false);
  out.push(dv.getBigInt64(0, true).toString(16));
  out.push(dv.getBigInt64(0, false).toString(16));
  out.push(dv.getBigUint64(8, false).toString(16));
  return out.join(",");
}

function testBigIntAddSub() {
  const a0 = 0xffffffffffffffffffffffffffffffffffffffffffffffff0000000000000011n;
  const b0 = 0x0000000000000001ffffffffffffffffffffffffffffffffffffffffffffffffn;
  const c0 = 0xfffffffffffffffffffffffffffffffeffffffffffffffffffffffffeeeeeeeen;
  let acc = a0;
  for (let i = 0; i < 60; i++) {
    const s = acc + b0;
    const d1 = s - c0;
    const d2 = c0 - b0;
    const d3 = a0 - a0;
    const d4 = -b0 - a0;
    const d5 = a0 + -c0;
    acc = (d1 ^ d2 ^ d3 ^ (-d4) ^ (d5 < 0n ? -d5 : d5)) + 1n;
    // Keep 4 limbs across iterations.
    acc = (acc & ((1n << 256n) - 1n)) | (1n << 250n);
  }
  return acc.toString(16);
}

console.log(testDataView() + "|" + testBigIntAddSub());
