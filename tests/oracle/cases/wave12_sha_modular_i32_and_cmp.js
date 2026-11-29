function rotr(word, shift) {
  return (word << (32 - shift)) | (word >>> shift);
}

class MiniSha {
  constructor() {
    this.A = 0x6a09e667 | 0;
    this.B = 0xbb67ae85 | 0;
    this.C = 0x3c6ef372 | 0;
    this.D = 0xa54ff53a | 0;
    this.E = 0x510e527f | 0;
    this.F = 0x9b05688c | 0;
    this.G = 0x1f83d9ab | 0;
    this.H = 0x5be0cd19 | 0;
  }
  process(K, W, insn) {
    let { A, B, C, D, E, F, G, H } = this;
    for (let i = 0; i < 64; i++) {
      const sigma1 = rotr(E, 6) ^ rotr(E, 11) ^ rotr(E, 25);
      const chi = (E & F) ^ (~E & G);
      const T1 = (H + sigma1 + chi + K[i] + W[i]) | 0;
      const sigma0 = rotr(A, 2) ^ rotr(A, 13) ^ rotr(A, 22);
      const maj = (A & B) ^ (A & C) ^ (B & C);
      const T2 = (sigma0 + maj) | 0;
      H = G;
      G = F;
      F = E;
      E = (D + T1) | 0;
      D = C;
      C = B;
      B = A;
      A = (T1 + T2) | 0;
    }
    const W15h = W[15] | 0;
    const f7 = insn >>> 25;
    const flag = (f7 & 0x20) === 0 ? 1 : 2;
    const flag2 = (f7 & 0x20) < 32 ? 4 : 8;
    this.A = (A + this.A + W15h + flag + flag2) | 0;
    this.B = (B + this.B) | 0;
    this.C = (C + this.C) | 0;
    this.D = (D + this.D) | 0;
    this.E = (E + this.E) | 0;
    this.F = (F + this.F) | 0;
    this.G = (G + this.G) | 0;
    this.H = (H + this.H) | 0;
  }
}

const K = new Uint32Array(64);
const W = new Uint32Array(64);
for (let i = 0; i < 64; i++) {
  K[i] = (0x80000001 + i * 0x9e3779b1) >>> 0;
  W[i] = (0xffffffff - i * 0x1234567) >>> 0;
}

const s = new MiniSha();
for (let r = 0; r < 500; r++) {
  s.process(K, W, r & 1 ? 0x40000000 : 0x00000000);
}
const afterInt = [s.A, s.B, s.C, s.D, s.E, s.F, s.G, s.H].join(",");

// Trigger deopt after warmup by assigning a fractional float to `H` and `D`.
s.H = 0.5;
s.D = 1.75;
s.process(K, W, 0x40000000);
const afterFloat = [s.A, s.B, s.C, s.D, s.E, s.F, s.G, s.H].join(",");

console.log(afterInt + "|" + afterFloat);
