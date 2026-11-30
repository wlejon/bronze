'use strict';

// Wave 36 regression test: known-branch jump threading + loop ParamGuard unboxing.

// 1. Deflate-style longest_match hot do/while with short-circuit && and --chain !== 0
function scanChain(prev, curMatch, wmask, limit, maxChain, prevLen, goodMatch) {
  let chainLength = maxChain;
  if (prevLen >= goodMatch) chainLength >>= 2;
  let hits = 0;
  do {
    hits = (hits + (curMatch & 15)) | 0;
  } while ((curMatch = prev[curMatch & wmask]) > limit && --chainLength !== 0);
  return hits + chainLength * 1000 + curMatch;
}

const prev = new Int32Array(128);
for (let i = 0; i < prev.length; i++) {
  prev[i] = i > 3 ? i - 1 : 1;
}

let warmSum = 0;
for (let i = 0; i < 400; i++) {
  warmSum += scanChain(prev, 100 + (i & 15), 127, 20, 64, i & 7, 4);
}

// Non-i32 deopt inputs (float / NaN / string / object valueOf)
let edgeSum = 0;
edgeSum += scanChain(prev, 50, 127, 10, 4.5, 1, 4);
edgeSum += scanChain(prev, 50, 127, 10, NaN, 1, 4);
edgeSum += scanChain(prev, 50, 127, 10, '5', 1, 4);

// 2. Multi-clause && / || short-circuit chains: exact evaluation order & non-boolean values
function testShortCircuitOrder() {
  const log = [];
  function probe(name, val) {
    log.push(name);
    return val;
  }

  const r1 = probe('a1', 1) && probe('a2', 'mid') && probe('a3', 0) && probe('a4', 'never');
  const r2 = probe('b1', 0) || probe('b2', '') || probe('b3', null) || probe('b4', 'ok') || probe('b5', 'never');
  const r3 = (probe('c1', true) && probe('c2', false)) || (probe('c3', 0) && probe('c4', 'never')) || probe('c5', 7);
  const r4 = !probe('d1', 0) && !probe('d2', false) && probe('d3', 42);
  const r5 = probe('e1', undefined) ?? probe('e2', null) ?? probe('e3', 0) ?? probe('e4', 'never');

  // Inside condition position (triggers Form A bool param + Form B unbox.bool chains)
  let condCount = 0;
  for (let i = 0; i < 60; i++) {
    const a = i & 1;
    const b = (i >> 1) & 1;
    const c = (i >> 2) & 1;
    const d = (i >> 3) & 1;
    if ((a && b) || (!c && d && i > 5)) {
      condCount++;
    }
    if ((a || b || c) && !(d && i === 12)) {
      condCount += 2;
    }
  }

  return [r1, String(r2), r3, r4, r5, condCount, log.join(',')].join('|');
}

// 3. Nested loops with && / ||, break, continue, and try/catch
function nestedLoopThrow(limit) {
  let acc = 0;
  outer: for (let i = 0; i < limit; i++) {
    let j = 6;
    while (j > 0 && i !== 9) {
      j--;
      if (j === 2 && (i % 3 === 0 || i % 5 === 0)) continue;
      if (i === 7 && j < 3) break outer;
      try {
        if ((i === 4 || i === 8) && j === 1) {
          throw new Error('boom_' + i);
        }
        acc += i * 10 + j;
      } catch (e) {
        acc += e.message.length;
      }
    }
  }
  return acc;
}

console.log(warmSum, edgeSum, testShortCircuitOrder(), nestedLoopThrow(12));
