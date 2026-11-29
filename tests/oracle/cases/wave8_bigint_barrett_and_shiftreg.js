function checkMod(a, b) {
  const r = a % b;
  const q = a / b;
  if (q * b + r !== a) throw new Error("identity mismatch");
  const absR = r < 0n ? -r : r;
  const absB = b < 0n ? -b : b;
  if (absR >= absB) throw new Error("range mismatch");
  if (r !== 0n && (r < 0n) !== (a < 0n)) throw new Error("sign mismatch");
  return r;
}

const p256 = (1n << 256n) - (1n << 32n) - 977n;
const ed = (1n << 255n) - 19n;
const m3 = (1n << 192n) - 237n;
const m2 = (1n << 128n) - 159n;
const w2 = 1n << 128n;
const w3 = 1n << 192n;
const w2p1 = (1n << 128n) + 1n;
const max4 = (1n << 256n) - 1n;
const moduli = [p256, ed, m3, m2, w2, w3, w2p1, max4];

let acc = 0n;
const mask = (1n << 260n) - 1n;
for (let k = 0; k < 4; k++) {
  for (let i = 0; i < moduli.length; i++) {
    const b = moduli[i];
    const samples = [
      0n,
      1n,
      b - 1n,
      b,
      b + 1n,
      2n * b - 1n,
      (b * b) % (1n << 512n),
      ((1n << 510n) - 1234567890123456789n - BigInt(i * 17 + k)),
    ];
    for (let j = 0; j < samples.length; j++) {
      const a = samples[j];
      acc = ((acc << 3n) + checkMod(a, b)) & mask;
      acc = ((acc << 1n) + checkMod(-a, b)) & mask;
      acc = (acc + checkMod(a, -b)) & mask;
      acc = (acc + checkMod(-a, -b)) & mask;
    }
  }
}

const iv = new Uint32Array([
  1779033703, 3144134277, 1013904242, 2773480762,
  1359893119, 2600822924, 528734635, 1541459225,
]);
const w = new Uint32Array(64);
for (let i = 0; i < 64; i++) w[i] = (i * 2654435761) >>> 0;

function rotr(x, n) {
  return (x >>> n) | (x << (32 - n));
}

function shaRound(state, words) {
  let [A, B, C, D, E, F, G, H] = state;
  for (let i = 0; i < 64; i++) {
    const s1 = rotr(E, 6) ^ rotr(E, 11) ^ rotr(E, 25);
    const ch = (E & F) ^ (~E & G);
    const t1 = (H + s1 + ch + words[i]) | 0;
    const s0 = rotr(A, 2) ^ rotr(A, 13) ^ rotr(A, 22);
    const maj = (A & B) ^ (A & C) ^ (B & C);
    const t2 = (s0 + maj) | 0;
    H = G;
    G = F;
    F = E;
    E = (D + t1) | 0;
    D = C;
    C = B;
    B = A;
    A = (t1 + t2) | 0;
  }
  state[0] = (state[0] + A) >>> 0;
  state[1] = (state[1] + B) >>> 0;
  state[2] = (state[2] + C) >>> 0;
  state[3] = (state[3] + D) >>> 0;
  state[4] = (state[4] + E) >>> 0;
  state[5] = (state[5] + F) >>> 0;
  state[6] = (state[6] + G) >>> 0;
  state[7] = (state[7] + H) >>> 0;
}

const st = new Uint32Array(iv);
for (let i = 0; i < 2000; i++) {
  shaRound(st, w);
}
console.log(acc.toString(16));
console.log(st[0] + "," + st[4] + "," + st[7]);
