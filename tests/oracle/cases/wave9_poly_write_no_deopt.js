function finishNodeAt(node, type, endIdx, opts) {
  node.type = type;
  node.end = endIdx;
  if (opts && opts.neverHitFlag) {
    // Unentered branch triggers S+ optimistic copy
    node.type = node.type + "_never";
    node.end = node.end + 1;
  }
  return node;
}

class N0 { constructor() { this.type = ""; this.end = 0; this.a = 1; } }
class N1 { constructor() { this.type = ""; this.end = 0; this.b = 2; } }
class N2 { constructor() { this.type = ""; this.end = 0; this.c = 3; } }
class N3 { constructor() { this.type = ""; this.end = 0; this.d = 4; } }
class N4 { constructor() { this.type = ""; this.end = 0; this.e = 5; } }
class N5 { constructor() { this.type = ""; this.end = 0; this.f = 6; } }
class N6 { constructor() { this.type = ""; this.end = 0; this.g = 7; } }
class N7 { constructor() { this.type = ""; this.end = 0; this.h = 8; } }

const ctors = [N0, N1, N2, N3, N4, N5, N6, N7];
const types = ["Id", "Lit", "Call", "Bin", "If", "Var", "Fn", "Ret"];
const opts = { neverHitFlag: false };

function parseAll(iters) {
  let sum = 0;
  let lastType = "";
  for (let i = 0; i < iters; i++) {
    const idx = i & 7;
    const n = new ctors[idx]();
    finishNodeAt(n, types[idx], i + 10, opts);
    sum += n.end;
    lastType = n.type;
  }
  return sum + ":" + lastType;
}

console.log(parseAll(4000));
