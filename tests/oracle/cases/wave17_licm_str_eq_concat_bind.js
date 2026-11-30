"use strict";

// Wave 17 oracle test:
// 1. TypedArray conditional loads/stores inside loops (non_trapping_load hoisting).
// 2. Interned-string === / !== against literals, heap strings, views, UTF-16, numbers, null/undef/obj/sym.
// 3. Array.prototype.concat spreadability (bare arrays, expando override, SubArr, plain obj + custom proto).
// 4. Function.prototype.bind fast trampoline (0 bound args JS + native, short argc, >0 args, nested bind).

function longestMatchLike(win, u16, startPos, maxSteps) {
  let best = 0;
  let len = 16;
  let pos = startPos | 0;
  for (let steps = 0; steps < maxSteps && pos >= 2; steps++) {
    if (win[pos] === win[startPos] && win[pos + 1] === win[startPos + 1]) {
      best = (best + u16[pos & 31] + 1) | 0;
    } else if ((steps & 3) === 0) {
      u16[pos & 31] = (u16[pos & 31] + 3) & 0xffff;
      if (len === 0) break;
    }
    pos = (pos - 3) | 0;
  }
  return (best ^ u16[5]) | 0;
}

function classifyNodeType(t) {
  if (
    t === "FunctionDeclaration" ||
    t === "FunctionExpression" ||
    t === "ArrowFunctionExpression" ||
    t === "ObjectMethod" ||
    t === "ClassMethod" ||
    t === "BlockStatement" ||
    t === "Program" ||
    t === "ForStatement" ||
    t === "WhileStatement" ||
    t === "DoWhileStatement" ||
    t === "ForInStatement" ||
    t === "ForOfStatement" ||
    t === "SwitchStatement" ||
    t === "CatchClause" ||
    t === "StaticBlock" ||
    t === "Identifier"
  ) {
    return 1;
  }
  if (t !== "NumericLiteral" && t !== "StringLiteral") return 2;
  return 0;
}

function testStringEq() {
  const heapBlock = "Block" + "Statement";
  const longViewA = ("prefix_" + "0123456789abcdef".repeat(6) + "_Block").slice(-5);
  const utf16Str = "Identifier\u00e9".slice(0, 10);
  const cases = [
    "FunctionDeclaration",
    "Identifier",
    heapBlock,
    "NumericLiteral",
    "UnknownType",
    longViewA,
    utf16Str,
    42,
    -0,
    NaN,
    true,
    false,
    null,
    undefined,
    { type: "Identifier" },
    Symbol.iterator,
  ];
  let sum = 0;
  for (let round = 0; round < 30; round++) {
    for (let i = 0; i < cases.length; i++) {
      const c = cases[i];
      sum += classifyNodeType(c) * (i + 1);
      if (c === "BlockStatement") sum += 7;
      if (c !== "FunctionDeclaration") sum += 1;
      if ("Identifier" === c) sum += 3;
    }
  }
  return sum;
}

function testConcat() {
  const a = [1, 2];
  const b = [3, 4];
  const resBare = a.concat(b, 5);

  const noSpread = [10, 20];
  noSpread[Symbol.isConcatSpreadable] = false;
  const resNoSpread = [].concat(noSpread);

  class SubArr extends Array {}
  const sub = new SubArr(7, 8);
  const subHidden = new SubArr(9, 10);
  subHidden[Symbol.isConcatSpreadable] = false;
  const resSub = [].concat(sub, subHidden);

  const plainNormal = { 0: "x", length: 1 };
  const plainSpreadable = { 0: "y", 1: "z", length: 2, [Symbol.isConcatSpreadable]: true };
  const customProto = { [Symbol.isConcatSpreadable]: true };
  const inheritedSpreadable = Object.create(customProto);
  inheritedSpreadable[0] = "p";
  inheritedSpreadable.length = 1;
  const resObj = [].concat(plainNormal, plainSpreadable, inheritedSpreadable);

  return [
    resBare.join(","),
    resNoSpread.length + ":" + resNoSpread[0].length,
    resSub.length + ":" + resSub[0] + ":" + Array.isArray(resSub[2]),
    resObj.length + ":" + typeof resObj[0] + ":" + resObj[1] + ":" + resObj[2] + ":" + resObj[3],
  ].join(";");
}

function testBind() {
  function sum3(a, b, c) {
    return (this.base + a * 2 + b * 3 + (c === undefined ? 100 : c)) | 0;
  }
  const ctx1 = { base: 10 };
  const ctx2 = { base: 1000 };
  const b0 = sum3.bind(ctx1);
  const b1 = sum3.bind(ctx1, 5);
  const bNested = sum3.bind(ctx1, 2).bind(ctx2, 4);
  const arr = [10, 20, 30];
  const sliceBound = Array.prototype.slice.bind(arr);

  let acc = 0;
  for (let i = 0; i < 400; i++) {
    acc = (acc + b0(1, 2, 3) + b0(1, 2) + b1(3, 4) + bNested(6) + sliceBound(1).length) | 0;
  }
  const arrow = (x) => x + 7;
  const bArrow = arrow.bind(ctx2);

  let target = function(x) { return x + 11; };
  const proxy = new Proxy(target, {
    apply(t, th, args) { return t.apply(th, args) + 5; },
  });
  const bProxy = proxy.bind(null, 3);
  return [acc, bArrow(20), bProxy()].join(",");
}

const win = new Uint8Array(64);
const u16 = new Uint16Array(32);
for (let i = 0; i < 64; i++) win[i] = (i * 5) & 7;
for (let i = 0; i < 32; i++) u16[i] = i + 1;
win[10] = win[58];
win[11] = win[59];

let lm = 0;
for (let i = 0; i < 50; i++) {
  lm = (lm ^ longestMatchLike(win, u16, 58, 18)) | 0;
}

console.log([lm, testStringEq(), testConcat(), testBind()].join("|"));
