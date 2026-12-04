// Cross-input PGO resilience: training exercises only subset of switch arms,
// one object shape, and one arithmetic branch; real execution exercises
// unseen switch arms (typed-array + int math via per-site StaticEvidence),
// extended shapes (ShapeHasOwn fallback in conservative S), and distinct
// polymorphic shapes without retiring hot functions to G.
const TRAINING = Math.random() < 0.5;

function evalOps(ops, regs, mem) {
  let acc = 0;
  for (let i = 0; i < ops.length; i++) {
    const op = ops[i] & 7;
    const a = regs[i & 3] | 0;
    const b = regs[(i + 1) & 3] | 0;
    switch (op) {
      case 0:
        acc = (acc + ((a + b) | 0)) | 0;
        break;
      case 1:
        acc = (acc ^ (a & 0xff)) | 0;
        break;
      case 2:
        // Unentered during training: bitwise/int ops + TypedArray load/store.
        mem[i & 15] = (a ^ b) & 0xff;
        acc = (acc + (a >> (b & 3)) + mem[(i + 1) & 15]) | 0;
        break;
      case 3:
        acc = (acc + Math.imul(a, b) + ((a >>> 2) | 0)) | 0;
        break;
      default:
        acc = (acc - b) | 0;
        break;
    }
  }
  return acc | 0;
}

class BaseNode {
  constructor(t, v) { this.type = t; this.value = v; }
}
class ExtNode extends BaseNode {
  constructor(t, v, extra) { super(t, v); this.extra = extra; }
}
class AltNode {
  constructor(extra, t, v) { this.tag = extra; this.type = t; this.value = v; }
}

function sumNodes(list) {
  let s = 0;
  for (let i = 0; i < list.length; i++) {
    const n = list[i];
    s += n.type * 3 + n.value;
    n.value = (n.value + 1) & 255;
  }
  return s;
}

const regs = new Int32Array([17, -43, 91, 128]);
const mem = new Uint8Array(16);
const trainOps = new Uint8Array(64);
const testOps = new Uint8Array(64);
for (let i = 0; i < 64; i++) {
  trainOps[i] = i & 1;
  testOps[i] = i & 3;
}
const baseList = [], mixedList = [];
for (let i = 0; i < 12; i++) {
  baseList.push(new BaseNode(i & 3, i * 5));
  mixedList.push(i % 3 === 0 ? new BaseNode(i & 3, i * 5)
               : i % 3 === 1 ? new ExtNode(i & 3, i * 5, i)
                             : new AltNode(i, i & 3, i * 5));
}

if (TRAINING) {
  console.error('TRAINING');
  let r = 0;
  for (let k = 0; k < 200; k++) r = (r + evalOps(trainOps, regs, mem) + sumNodes(baseList)) | 0;
  console.log(r);
} else {
  let r = 0;
  for (let k = 0; k < 200; k++) r = (r + evalOps(testOps, regs, mem) + sumNodes(mixedList)) | 0;
  console.log(r, mem[0], mem[7], mixedList[1].value, mixedList[2].value);
}
