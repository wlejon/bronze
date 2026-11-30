'use strict';

function dvSuite() {
  const buf = new ArrayBuffer(32);
  const bytes = new Uint8Array(buf);
  const dv = new DataView(buf, 4, 20);
  for (let i = 0; i < 32; i++) bytes[i] = i + 1;

  // Big-endian (omitted littleEndian + explicit false + undefined + mixed)
  const out = [];
  for (let i = 0; i < 3; i++) {
    out.push(dv.getUint32(0));
    out.push(dv.getUint32(4, false));
    out.push(dv.getUint32(8, undefined));
    out.push(dv.getInt32(12));
    out.push(dv.getUint32(0, true));
    out.push(dv.getInt32(4, true));
    out.push(dv.getUint32(i * 4, i % 2 === 1));
    out.push(dv.getInt32(i * 4 + 0.0, i % 2 === 0));
    out.push(dv.getUint32(-0.0));
  }

  // setUint32 with i32, f64, negative wrap, >2^31, BE & LE, dynamic littleEndian
  dv.setUint32(0, 0xdeadbeef);
  dv.setUint32(4, 0x12345678, true);
  dv.setUint32(8, -1, false);
  dv.setUint32(12, 3000000000.75, false);
  dv.setUint32(16, -0.0, true);
  out.push(dv.getUint32(0), dv.getUint32(4, true), dv.getInt32(8), dv.getUint32(12), dv.getUint32(16));
  out.push(bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9], bytes[10], bytes[11]);

  // Fractional, negative, OOB -> RangeError / truncation semantics
  try { out.push('frac:' + dv.getUint32(1.9, true)); } catch (e) { out.push('E:' + e.name); }
  try { out.push('oob:' + dv.getUint32(17)); } catch (e) { out.push('E:' + e.name); }
  try { out.push('neg:' + dv.getInt32(-1)); } catch (e) { out.push('E:' + e.name); }
  try { out.push('negset:' + dv.setUint32(-1, 5)); } catch (e) { out.push('E:' + e.name); }
  try { out.push('nanval:' + (dv.setUint32(0, NaN), dv.getUint32(0))); } catch (e) { out.push('E:' + e.name); }

  // Dynamic littleEndian non-boolean
  out.push(dv.getUint32(4, 1), dv.getUint32(4, 0), dv.getUint32(4, null));

  // Side-effecting valueOf on setUint32 / getUint32
  let order = [];
  const objPos = { valueOf() { order.push('pos'); return 0; } };
  const objVal = { valueOf() { order.push('val'); return 0x01020304; } };
  dv.setUint32(objPos, objVal, false);
  out.push(order.join(','), dv.getUint32(0));

  // Resizable ArrayBuffer + auto-length DataView + shrink -> TypeError
  const rab = new ArrayBuffer(16, { maxByteLength: 32 });
  const rdv = new DataView(rab);
  rdv.setUint32(4, 0x11223344, false);
  out.push(rdv.getUint32(4));
  rab.resize(4);
  try { out.push(rdv.getUint32(0)); } catch (e) { out.push('R:' + e.name); }
  try { out.push(rdv.getUint32(4)); } catch (e) { out.push('R:' + e.name); }

  // Detached buffer -> TypeError
  const dbuf = new ArrayBuffer(16);
  const ddv = new DataView(dbuf);
  ddv.setUint32(0, 77);
  out.push(ddv.getUint32(0));
  dbuf.transfer();
  try { out.push(ddv.getUint32(0)); } catch (e) { out.push('D:' + e.name); }

  console.log(out.join('|'));
}

function licmLoopSuite() {
  const ta = new Uint16Array(64);
  const arr = [];
  for (let i = 0; i < 64; i++) {
    ta[i] = (i * 37) & 0xffff;
    arr.push(i * 3 + 1);
  }
  let acc = 0;
  for (let i = 0; i < 64; i++) {
    if ((i & 1) === 0) {
      acc = (acc + ta[(i * 7) & 63] + arr[i]) | 0;
    } else {
      ta[i] = (ta[i] + 1) & 0xffff;
      acc ^= arr[i];
    }
  }
  console.log('licm:' + acc + ':' + ta[15] + ':' + arr[10]);
}

function applySuite() {
  function sumMany(a, b, c, d, e, f, g, h, i, j, k, l) {
    return [a, b, c, d, e, f, g, h, i, j, k, l].map(x => x === undefined ? 'u' : String(x)).join(',');
  }
  function zero() { return 'z:' + arguments.length + ':' + (this && this.tag); }
  const ctx = { tag: 'ok' };
  const shifted = [99, 10, 20, 30];
  shifted.shift();
  const holed = [1, , 3, 4];
  const big = [];
  for (let i = 0; i < 20; i++) big.push(i + 1);

  console.log(zero.apply(ctx, []));
  console.log(sumMany.apply(null, []));
  console.log(sumMany.apply(null, [1, 2, 3]));
  console.log(sumMany.apply(null, shifted));
  console.log(sumMany.apply(null, holed));
  console.log(sumMany.apply(null, [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14]));
  console.log(sumMany.apply(null, big));
  console.log(Math.max.apply(null, [3, 9, 2, 15, 7, 11, 4, 18, 6, 22, 1, 8]));
}

dvSuite();
licmLoopSuite();
applySuite();
