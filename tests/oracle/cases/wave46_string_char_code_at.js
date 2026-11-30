'use strict';

// Wave 46 regression test: inline Op::StringCharCodeAt lowering, View/UTF-16/OOB
// paths, 0-arg charCodeAt(), non-number index coercion & side effects, and PGO loops.

function codeAtSafe(s, idx) {
  return s.charCodeAt(idx);
}

// 1. Flat Latin-1, OOB, special doubles, 0-arg, and non-number arguments.
const latin1 = 'ABCxyz012';
const empty = '';
const basicResults = [];
for (let iter = 0; iter < 150; iter++) {
  if (iter === 149) {
    basicResults.push(
      codeAtSafe(latin1, 0),
      codeAtSafe(latin1, 4),
      codeAtSafe(latin1, latin1.length - 1),
      codeAtSafe(latin1, latin1.length),
      codeAtSafe(latin1, -1),
      codeAtSafe(latin1, 1000),
      codeAtSafe(latin1, 4294967296), // 2^32 -> out of bounds (NaN), NOT 0!
      codeAtSafe(latin1, 1e20),
      codeAtSafe(latin1, NaN),        // NaN -> 0
      codeAtSafe(latin1, Infinity),
      codeAtSafe(latin1, -Infinity),
      codeAtSafe(latin1, -0.5),       // trunc(-0.5) -> 0
      codeAtSafe(latin1, 1.9),        // trunc(1.9) -> 1
      codeAtSafe(latin1, -0),
      latin1.charCodeAt(),            // 0-arg -> index 0
      empty.charCodeAt(),
      codeAtSafe(empty, 0),
      codeAtSafe(empty, NaN),
      codeAtSafe(empty, -1),
      codeAtSafe(latin1, undefined),
      codeAtSafe(latin1, '2'),
      codeAtSafe(latin1, true)
    );
  } else {
    codeAtSafe(latin1, iter % 12 - 1);
  }
}

// 2. UTF-16 BMP + surrogate pairs (both flat and concatenated View strings).
const utf16Flat = 'a\u03b1\uD83D\uDE00z';
let latin1View = '';
let utf16View = '';
for (let i = 0; i < 200; i++) {
  latin1View += 'abcd';
  utf16View += 'x\u03b1\uD83D\uDE00';
}
let utf16Sum = 0;
let viewSum = 0;
for (let r = 0; r < 120; r++) {
  for (let i = 0; i <= utf16Flat.length; i++) {
    const c = utf16Flat.charCodeAt(i);
    if (!Number.isNaN(c)) utf16Sum += c;
  }
  if (r === 119) {
    for (let i = 0; i <= latin1View.length; i++) {
      const c1 = latin1View.charCodeAt(i);
      const c2 = utf16View.charCodeAt(i);
      if (!Number.isNaN(c1)) viewSum += c1;
      if (!Number.isNaN(c2)) viewSum += c2;
    }
  }
}

// 3. Property-slot number index & tight loop (exercises unboxed i32 and f64 forms).
function scanTokens(src) {
  const st = { pos: 0 };
  let acc = 0;
  let oobCount = 0;
  while (st.pos <= src.length) {
    const ch = src.charCodeAt(st.pos);
    if (Number.isNaN(ch)) {
      oobCount++;
    } else {
      acc = (acc * 31 + ch) | 0;
    }
    st.pos += 1;
  }
  return acc + ':' + oobCount;
}
let scanRes = '';
for (let i = 0; i < 150; i++) scanRes = scanTokens(latin1View);

// 4. ValueOf side effects including unused result + non-string receiver fallback.
let sideEffects = 0;
const boxIdx = {
  valueOf() {
    sideEffects++;
    return 3;
  }
};
const usedSide = codeAtSafe(latin1, boxIdx);
latin1.charCodeAt(boxIdx);
latin1.charCodeAt(); // unused 0-arg pure
const customRecv = {
  charCodeAt(i) {
    sideEffects++;
    return 900 + (i | 0);
  }
};
const customRes = codeAtSafe(customRecv, 7);

print(basicResults.join(','));
print([utf16Flat.charCodeAt(0), utf16Flat.charCodeAt(1), utf16Flat.charCodeAt(2),
       utf16Flat.charCodeAt(3), utf16Flat.charCodeAt(4), utf16Flat.charCodeAt(5)].join(','));
print(utf16Sum, viewSum, scanRes, usedSide, sideEffects, customRes);
