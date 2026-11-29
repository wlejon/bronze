function checkTypeof(v) {
  return typeof v;
}

function testAllTypeof() {
  class Cls {
    constructor(x) { this.x = x; }
  }
  const vals = [
    undefined,
    null,
    true,
    false,
    0,
    -0,
    1.5,
    NaN,
    42,
    "",
    "abc",
    Symbol("s"),
    123n,
    {},
    [],
    function f() {},
    () => {},
    Cls,
    new Proxy({}, {}),
    new Proxy(function () {}, {}),
  ];
  const out = [];
  for (let r = 0; r < 200; r++) {
    for (let i = 0; i < vals.length; i++) {
      const t = checkTypeof(vals[i]);
      if (r === 199) out.push(t);
    }
  }
  return out.join(",");
}

function makeCounter(seed, label) {
  let count = seed;
  function namedInc(step) {
    count += step;
    return label + ":" + count;
  }
  const arrowInc = (step = 1) => {
    count += step;
    return count;
  };
  return { namedInc, arrowInc };
}

class Box {
  constructor(v) { this.v = v; }
  get() { return this.v; }
}

function testClosureCreation() {
  let acc = 0;
  let lastStr = "";
  let namesOk = 0;
  let lensOk = 0;
  let instOk = 0;
  for (let i = 0; i < 6000; i++) {
    const c = makeCounter(i & 15, "k");
    if (c.namedInc.name === "namedInc") namesOk++;
    if (c.namedInc.length === 1) lensOk++;
    lastStr = c.namedInc(2);
    acc = (acc + c.arrowInc(3) + c.arrowInc()) | 0;
    const anon = function (a, b) { return a + b + (i & 3); };
    if (anon.name === "anon" && anon.length === 2) namesOk++;
    acc = (acc + anon(1, 2)) | 0;
    if ((i & 63) === 0) {
      const b = new Box(acc);
      if (b instanceof Box) instOk += b.get() & 7;
    }
  }
  return [acc, lastStr, namesOk, lensOk, instOk].join("|");
}

console.log(testAllTypeof() + "||" + testClosureCreation());
