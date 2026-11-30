'use strict';

// 1. Polymorphic instanceof across >= 16 distinct subclass hierarchies,
// primitives, site-cell memo, mega_instanceof table, and mid-run prototype
// mutations / Symbol.hasInstance invalidation.
function instanceofSuite() {
  class BaseA { constructor(v) { this.v = v; } }
  class BaseB { constructor(v) { this.v = v; } }
  const subCtors = [];
  const objs = [];
  for (let i = 0; i < 18; i++) {
    const P = i % 2 === 0 ? BaseA : BaseB;
    const C = class extends P {
      constructor(v) { super(v); this['p' + (i % 5)] = i; }
    };
    subCtors.push(C);
    objs.push(new C(i));
  }
  const ta = new Uint16Array(4);
  const arr = [1, 2, 3];
  const sym = Symbol('s');

  function probe(items, target) {
    let acc = 0;
    for (let r = 0; r < 6; r++) {
      for (let i = 0; i < items.length; i++) {
        const isHit = items[i] instanceof target;
        // Exercise both branchy and numeric/boolean uses of instanceof result
        acc = (acc * 3 + (isHit ? 1 : 0)) | 0;
        if (isHit) acc = (acc + 7) | 0;
      }
    }
    return acc;
  }

  const allInputs = [...objs, ta, arr, null, undefined, 42, 'str', true, sym];
  const beforeA = probe(allInputs, BaseA);
  const beforeB = probe(allInputs, BaseB);
  const beforeU16 = probe(allInputs, Uint16Array);
  const beforeArr = probe(allInputs, Array);

  // Polymorphic ctor at a single instanceof site too:
  let polyCtorAcc = 0;
  for (let r = 0; r < 8; r++) {
    for (let i = 0; i < subCtors.length; i++) {
      if (objs[i] instanceof subCtors[i]) polyCtorAcc++;
      if (objs[(i + 1) % subCtors.length] instanceof subCtors[i]) polyCtorAcc += 100;
    }
  }

  // Warm mega_instanceof then mutate prototypes:
  // (a) Object.setPrototypeOf on an instance / prototype
  Object.setPrototypeOf(objs[0], BaseB.prototype);
  const afterSetProtoA = probe(allInputs, BaseA);
  const afterSetProtoB = probe(allInputs, BaseB);

  // (b) Reassign Ctor.prototype
  function DynCtor() {}
  const d0 = new DynCtor();
  let dynHits = 0;
  for (let i = 0; i < 10; i++) {
    if (i === 5) DynCtor.prototype = { flipped: true };
    dynHits += (d0 instanceof DynCtor) ? (1 << i) : 0;
  }

  // (c) Define [Symbol.hasInstance] on a class after warming
  let hasInstCalls = 0;
  Object.defineProperty(BaseA, Symbol.hasInstance, {
    value(inst) {
      hasInstCalls++;
      return inst === ta;
    }
  });
  const afterHasInst = probe([objs[2], ta, arr, 0], BaseA);

  console.log('io:' + [
    beforeA, beforeB, beforeU16, beforeArr, polyCtorAcc,
    afterSetProtoA, afterSetProtoB, dynHits, hasInstCalls, afterHasInst
  ].join(','));
}

// 2. High-register-pressure loop (inspired by deflate_slow / longest_match)
// with >= 14 loop-carried variables where most are mutated only on rare
// branches and passed unchanged across backedges and interrupt polls.
function highPressureLoopSuite() {
  const win = new Uint8Array(256);
  const prev = new Uint16Array(128);
  for (let i = 0; i < 256; i++) win[i] = (i * 37 + (i >> 2)) & 0xff;
  for (let i = 0; i < 128; i++) prev[i] = (i > 3) ? (i - 3) : 0;

  function runMatch(s, curMatch, startLen, niceLen, maxChain) {
    let bestLen = startLen | 0;
    let bestMatch = 0;
    let limit = (curMatch > 40) ? (curMatch - 40) : 0;
    let matchStart = s.matchStart | 0;
    let wMask = s.wMask | 0;
    let scan = s.strstart | 0;
    let chain = maxChain | 0;
    let scanEnd1 = win[(scan + bestLen - 1) & 255];
    let scanEnd = win[(scan + bestLen) & 255];
    let aux1 = (s.seed1 + 11) | 0;
    let aux2 = (s.seed2 + 23) | 0;
    let aux3 = (s.seed3 + 31) | 0;
    let aux4 = (s.seed4 + 41) | 0;
    let aux5 = (s.seed5 + 53) | 0;
    let cur = curMatch | 0;

    do {
      const m = cur;
      if (win[(m + bestLen) & 255] !== scanEnd ||
          win[(m + bestLen - 1) & 255] !== scanEnd1 ||
          win[m & 255] !== win[scan & 255]) {
        if ((chain & 7) === 3) aux1 = (aux1 + 1) | 0;
      } else {
        let len = 2;
        while (len < 16 && win[(scan + len) & 255] === win[(m + len) & 255]) {
          len++;
        }
        if (len > bestLen) {
          bestLen = len;
          bestMatch = m;
          matchStart = m;
          if (len >= niceLen) break;
          scanEnd1 = win[(scan + bestLen - 1) & 255];
          scanEnd = win[(scan + bestLen) & 255];
          aux2 = (aux2 ^ len) | 0;
          aux3 = (aux3 + bestMatch) | 0;
          aux4 = (aux4 + aux5) | 0;
        }
      }
      cur = prev[cur & wMask];
    } while (cur > limit && --chain !== 0);

    return (bestLen + bestMatch * 3 + matchStart * 5 + aux1 + aux2 + aux3 + aux4 + aux5) | 0;
  }

  const state = { matchStart: 1, wMask: 127, strstart: 100, seed1: 1, seed2: 2, seed3: 3, seed4: 4, seed5: 5 };
  let total = 0;
  for (let i = 20; i < 120; i++) {
    state.strstart = (i + 17) & 127;
    total = (total + runMatch(state, i, 2, 12, 32)) | 0;
  }
  console.log('loop:' + total);
}

instanceofSuite();
highPressureLoopSuite();
