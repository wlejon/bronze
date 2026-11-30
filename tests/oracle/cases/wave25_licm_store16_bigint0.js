'use strict';

function typedStoreNarrowSuite() {
  const u16 = new Uint16Array(12);
  const i16 = new Int16Array(12);
  const u8 = new Uint8Array(12);
  const i8 = new Int8Array(12);
  const uc = new Uint8ClampedArray(12);

  u16.fill(0x55aa);
  i16.fill(-12345);
  u8.fill(0x5a);
  i8.fill(-42);
  uc.fill(100);

  for (let i = 0; i < 6; i++) {
    const idx = i * 2 + 1;
    const dyn = (i * 70001 + 0x12345) | 0;
    u16[idx] = dyn;
    i16[idx] = dyn - 100000;
    u8[idx] = dyn;
    i8[idx] = dyn - 200;
    uc[idx] = i === 0 ? -5 : (i === 5 ? 300.5 : (i * 63.5));
  }
  // Check adjacent untouched elements were never clobbered by over-wide stores,
  // and check immediate stores of i8/i16/u8/u16.
  u16[0] = 0x123456;
  i16[0] = -32769;
  u8[0] = 259;
  i8[0] = 128;
  uc[0] = 2.5;
  uc[2] = 3.5;

  console.log('u16:' + Array.from(u16).join(','));
  console.log('i16:' + Array.from(i16).join(','));
  console.log('u8:' + Array.from(u8).join(','));
  console.log('i8:' + Array.from(i8).join(','));
  console.log('uc:' + Array.from(uc).join(','));
}

function licmBitcastSuite() {
  const buf = new Uint16Array(64);
  for (let i = 0; i < 64; i++) buf[i] = (i * 97 + 13) & 0xffff;
  let sum = 0;
  // Dominating read outside inner condition
  const len = buf.length;
  for (let i = 0; i < len; i++) {
    const head = buf[i];
    if ((head & 1) === 0) {
      let steps = 4;
      let cur = (i * 5) & 63;
      while (steps-- > 0) {
        sum = (sum + buf[cur]) | 0;
        cur = (cur + 7) & 63;
      }
    } else {
      buf[i] = (head + 1) & 0xffff;
    }
  }
  console.log('licm_ta:' + sum + ':' + buf[1] + ':' + buf[3]);
}

function bigIntSuite() {
  const P256 = (1n << 256n) - (1n << 224n) + (1n << 192n) + (1n << 96n) - 1n;
  const ED25519 = (1n << 255n) - 19n;
  const P256_N = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551n;

  const vals = [
    0n, 1n, -1n, 2n ** 64n - 1n, -(2n ** 64n),
    P256 - 1n, P256, P256 + 1n, P256 * 2n - 1n, P256 * 2n + 5n,
    ED25519 + 17n, ED25519 * 3n + 11n, P256_N + 123n, -(P256_N + 7n),
    (P256 - 3n) * (P256 - 5n)
  ];

  const cmpOut = [];
  for (let i = 0; i < vals.length; i++) {
    const x = vals[i];
    cmpOut.push((x < 0n ? 'L' : '.') + (x <= 0n ? 'E' : '.') + (x > 0n ? 'G' : '.') + (x >= 0n ? 'Q' : '.'));
  }
  console.log('bi0:' + cmpOut.join(','));

  const mods = [P256, ED25519, P256_N];
  const modOut = [];
  for (const x of vals) {
    for (const m of mods) {
      modOut.push((x % m).toString(16));
    }
  }
  console.log('mod:' + modOut.join('|'));
}

typedStoreNarrowSuite();
licmBitcastSuite();
bigIntSuite();
