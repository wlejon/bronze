function add64(Ah, Al, Bh, Bl) {
  const l = (Al >>> 0) + (Bl >>> 0);
  return { h: (Ah + Bh + ((l / 4294967296) | 0)) | 0, l: l | 0 };
}

class Sha256Like {
  A = 0; B = 0; C = 0; D = 0; E = 0; F = 0; G = 0; H = 0;
  constructor(iv) {
    this.A = iv[0] | 0; this.B = iv[1] | 0; this.C = iv[2] | 0; this.D = iv[3] | 0;
    this.E = iv[4] | 0; this.F = iv[5] | 0; this.G = iv[6] | 0; this.H = iv[7] | 0;
  }
  process(rounds) {
    let { A, B, C, D, E, F, G, H } = this;
    for (let i = 0; i < rounds; i++) {
      const s1 = ((E >>> 6) | (E << 26)) ^ ((E >>> 11) | (E << 21));
      const ch = (E & F) ^ (~E & G);
      const t1 = (H + s1 + ch + (i * 0x9e3779b9)) | 0;
      const s0 = ((A >>> 2) | (A << 30)) ^ ((A >>> 13) | (A << 19));
      const maj = (A & B) ^ (A & C) ^ (B & C);
      H = G | 0; G = F | 0; F = E | 0; E = (D + t1) | 0;
      D = C | 0; C = B | 0; B = A | 0; A = (t1 + s0 + maj) | 0;
    }
    this.A = (this.A + A) | 0; this.E = (this.E + E) | 0; this.H = (this.H + H) | 0;
  }
}

class Sha512Like {
  Ah = 0; Al = 0; Bh = 0; Bl = 0; Ch = 0; Cl = 0; Dh = 0; Dl = 0;
  Eh = 0; El = 0; Fh = 0; Fl = 0; Gh = 0; Gl = 0; Hh = 0; Hl = 0;
  constructor() {
    this.Ah = 0x6a09e667 | 0; this.Al = 0xf3bcc908 | 0;
    this.Bh = 0xbb67ae85 | 0; this.Bl = 0x84caa73b | 0;
    this.Ch = 0x3c6ef372 | 0; this.Cl = 0xfe94f82b | 0;
    this.Dh = 0xa54ff53a | 0; this.Dl = 0x5f1d36f1 | 0;
    this.Eh = 0x510e527f | 0; this.El = 0xade682d1 | 0;
    this.Fh = 0x9b05688c | 0; this.Fl = 0x2b3e6c1f | 0;
    this.Gh = 0x1f83d9ab | 0; this.Gl = 0xfb41bd6b | 0;
    this.Hh = 0x5be0cd19 | 0; this.Hl = 0x137e2179 | 0;
  }
  process(rounds) {
    let { Ah, Al, Bh, Bl, Ch, Cl, Dh, Dl, Eh, El, Fh, Fl, Gh, Gl, Hh, Hl } = this;
    for (let i = 0; i < rounds; i++) {
      const s1h = (Eh >>> 14) ^ (El << 18);
      const s1l = (El >>> 14) ^ (Eh << 18);
      const t1l = (Hl + s1l + (i * 17)) | 0;
      const t1h = (Hh + s1h + (i * 31)) | 0;
      Hh = Gh | 0; Hl = Gl | 0;
      Gh = Fh | 0; Gl = Fl | 0;
      Fh = Eh | 0; Fl = El | 0;
      ({ h: Eh, l: El } = add64(Dh | 0, Dl | 0, t1h | 0, t1l | 0));
      Dh = Ch | 0; Dl = Cl | 0;
      Ch = Bh | 0; Cl = Bl | 0;
      Bh = Ah | 0; Bl = Al | 0;
      Ah = (t1h + (Bh ^ Ch)) | 0;
      Al = (t1l + (Bl ^ Cl)) | 0;
    }
    this.Ah = (this.Ah + Ah) | 0;
    this.Al = (this.Al + Al) | 0;
    this.Eh = (this.Eh + Eh) | 0;
    this.Hl = (this.Hl + Hl) | 0;
  }
}

// Edge case: fractional initVal where (x + y) | 0 differs from ((x | 0) + (y | 0)) | 0!
function fracInitTest(initX) {
  let x = initX;
  let y = 1.5;
  for (let i = 0; i < 4; i++) {
    x = (x + y) | 0;
  }
  return x;
}

const s256 = new Sha256Like([0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]);
for (let i = 0; i < 1500; i++) s256.process(64);
console.log(s256.A + "," + s256.E + "," + s256.H);

const s512 = new Sha512Like();
for (let i = 0; i < 1500; i++) s512.process(80);
console.log(s512.Ah + "," + s512.Al + "," + s512.Eh + "," + s512.Hl);

console.log(fracInitTest(1.5) + "," + fracInitTest(2));
