'use strict';

// Wave 48 regression test: pre-interned key constants (box.str) and
// canonicalized multi-case string === chains via Op::StringInternProbe.

function classify2(s) {
  return s === 'BlockStatement' || s === 'Program';
}

function classifyScopable(nodeType) {
  if (
    nodeType === 'BlockStatement' ||
    nodeType === 'CatchClause' ||
    nodeType === 'DoWhileStatement' ||
    nodeType === 'ForInStatement' ||
    nodeType === 'ForOfStatement' ||
    nodeType === 'ForStatement' ||
    nodeType === 'FunctionDeclaration' ||
    nodeType === 'FunctionExpression' ||
    nodeType === 'ArrowFunctionExpression' ||
    nodeType === 'ObjectMethod' ||
    nodeType === 'ClassMethod' ||
    nodeType === 'ClassPrivateMethod' ||
    nodeType === 'StaticBlock' ||
    nodeType === 'Program' ||
    nodeType === 'WhileStatement' ||
    nodeType === 'WithStatement' ||
    nodeType === 'SwitchStatement' ||
    nodeType === 'TSModuleBlock' ||
    nodeType === 'ClassDeclaration' ||
    nodeType === 'ClassExpression' ||
    nodeType === 'a' ||
    nodeType === '' ||
    nodeType === 'caf\u00e9' ||
    nodeType === '\u03b1\uD83D\uDE00' ||
    nodeType === 'AAAAAAAAAAAAAAAAAAAA'
  ) {
    return 1;
  }
  return 0;
}

function switchKind(k) {
  switch (k) {
    case 'Identifier': return 1;
    case 'StringLiteral': return 2;
    case 'NumericLiteral': return 3;
    case 'caf\u00e9': return 4;
    case '\u03b1\uD83D\uDE00': return 5;
    case '': return 6;
    case 'a': return 7;
    default: return 0;
  }
}

// Non-interned dynamic strings (concatenation, slices, UTF-16 narrowed/non-narrowed, 0/1-char).
const dynBlock = 'Block' + 'Statement';
const dynProgram = ['Pro', 'gram'].join('');
const dynNoMatch = 'No' + 'Match';
const dynLongA = 'A'.repeat(20);
const dynEmpty = 'xyz'.slice(3);
const dynOne = String.fromCharCode(97);
const dynCafe = ('\u03b1caf\u00e9').slice(1); // UTF-16 -> Latin-1 slice check
const dynUtf16 = '\u03b1' + String.fromCodePoint(0x1F600);
const dynUtf16Ascii = ('\u0100' + 'Identifier').slice(1);
// Force an un-narrowed UTF-16 holding Latin-1 code units if possible via JSON/concat/replace:
let sideEffects = 0;
const trickObj = {
  toString() {
    sideEffects++;
    return 'BlockStatement';
  },
  valueOf() {
    sideEffects++;
    return 'BlockStatement';
  }
};

function checkAcrossDeopt(s, obj, n) {
  if (s === 'BlockStatement') return -1;
  let r = obj.x + obj.y;
  if (n > 0) r += obj.z(n);
  if (s === 'Program') return r + 100;
  if (s === 'Identifier') return r + 200;
  return r + (s === 'caf\u00e9' ? 300 : 0);
}

const dynProg2 = ['Pro', 'gram'].join('');
const dynId2 = ('\u0100' + 'Identifier').slice(1);
const deoptTarget = {
  x: 3,
  y: 4,
  z(v) { return v + 1; },
};

let acc = 0;
for (let i = 0; i < 160; i++) {
  acc += classifyScopable('Program');
  acc += classifyScopable(dynBlock);
  acc += classifyScopable(dynNoMatch);
  acc += classifyScopable(dynLongA);
  acc += classifyScopable(dynEmpty);
  acc += classifyScopable(dynOne);
  acc += classifyScopable(dynCafe);
  acc += classifyScopable(dynUtf16);
  acc += classifyScopable(undefined);
  acc += classifyScopable(null);
  acc += classifyScopable(0);
  acc += classifyScopable(NaN);
  acc += classifyScopable(true);
  acc += classifyScopable(false);
  acc += classifyScopable(trickObj);
  acc += switchKind('NumericLiteral') + switchKind(dynUtf16Ascii) + switchKind(dynUtf16) +
         switchKind(dynEmpty) + switchKind(dynOne) + switchKind(dynCafe) + switchKind(123);
  if (classify2(dynProgram) && !classify2(dynNoMatch)) acc += 1;
  acc += checkAcrossDeopt(i & 1 ? dynProg2 : dynId2, deoptTarget, i);
  acc += checkAcrossDeopt('BlockStatement', deoptTarget, i);
  acc += checkAcrossDeopt(dynCafe, deoptTarget, 0);
}

console.log(acc, sideEffects, classify2(dynBlock), switchKind(dynUtf16Ascii), classifyScopable('x'.repeat(20)));
