#!/usr/bin/env node
// Grammar-driven differential JS semantics fuzzer for Bronze.
//
// Generates deterministic JS programs targeting high-risk compiler/runtime
// corners (shape transitions, prototype mutations, getters, numeric/NaN/-0
// edges, typed-array aliasing, closures + try/catch/finally, PGO specialization
// + forced deopt, GC pressure) and compares Node (V8) against Bronze modes:
//   - run: `bronze run`
//   - aot: `bronze build` + execute
//   - pgo: `bronze build --harvest-out` -> train -> `bronze build --feedback-in` -> switch arm
//
// Usage:
//   node scripts/diff-fuzz-js.mjs [--count 60] [--seed 1] [--modes run,pgo]
//                                 [--verify] [--gc-stress] [--bronze PATH]
//                                 [--save-dir DIR] [--minimize]

import { spawnSync } from 'node:child_process';
import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const __dirname = dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = resolve(__dirname, '..');

// ---- CLI args ---------------------------------------------------------------

function parseArgs(argv) {
  const opts = {
    count: 50,
    seed: 1,
    modes: ['run', 'pgo'],
    verify: true,
    gcStress: false,
    minimize: true,
    bronze: '',
    saveDir: '',
    timeoutMs: 30000,
    keepWork: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--count') opts.count = parseInt(argv[++i], 10);
    else if (a === '--seed') opts.seed = parseInt(argv[++i], 10);
    else if (a === '--modes') opts.modes = argv[++i].split(',').map(s => s.trim()).filter(Boolean);
    else if (a === '--verify') opts.verify = true;
    else if (a === '--no-verify') opts.verify = false;
    else if (a === '--gc-stress') opts.gcStress = true;
    else if (a === '--no-minimize') opts.minimize = false;
    else if (a === '--bronze') opts.bronze = resolve(argv[++i]);
    else if (a === '--save-dir') opts.saveDir = resolve(argv[++i]);
    else if (a === '--timeout-ms') opts.timeoutMs = parseInt(argv[++i], 10);
    else if (a === '--keep-work') opts.keepWork = true;
    else if (a === '--help' || a === '-h') {
      console.log(
        'Usage: diff-fuzz-js.mjs [--count N] [--seed N] [--modes run,aot,pgo]\n' +
        '       [--verify|--no-verify] [--gc-stress] [--no-minimize]\n' +
        '       [--bronze PATH] [--save-dir DIR] [--timeout-ms MS]'
      );
      process.exit(0);
    }
  }
  if (!opts.bronze) {
    const ext = process.platform === 'win32' ? '.exe' : '';
    const candidates = [
      join(REPO_ROOT, 'build', 'src', 'cli', 'bronze' + ext),
      join(REPO_ROOT, 'build-release', 'src', 'cli', 'bronze' + ext),
    ];
    opts.bronze = candidates.find(p => existsSync(p)) || candidates[0];
  }
  return opts;
}

// ---- Deterministic PRNG (xoshiro128** / Mulberry32) -------------------------

class Rng {
  constructor(seed) {
    this.state = (seed >>> 0) || 0x9e3779b9;
  }
  next() {
    let t = (this.state += 0x6d2b79f5);
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  }
  int(lo, hi) {
    return lo + Math.floor(this.next() * (hi - lo + 1));
  }
  bool(p = 0.5) {
    return this.next() < p;
  }
  pick(arr) {
    return arr[this.int(0, arr.length - 1)];
  }
}

// ---- Canonical value printer prologue ---------------------------------------

const PROLOGUE = `
function __fmt(v) {
  if (typeof v === 'number') {
    if (Number.isNaN(v)) return 'NaN';
    if (Object.is(v, -0)) return '-0';
    if (!Number.isFinite(v)) return v > 0 ? 'Inf' : '-Inf';
    return String(v);
  }
  if (v === null) return 'null';
  if (v === undefined) return 'undef';
  if (typeof v === 'boolean' || typeof v === 'string') return String(v);
  if (Array.isArray(v)) return '[' + v.map(__fmt).join(',') + ']';
  if (ArrayBuffer.isView(v)) return 'TA(' + Array.from(v, __fmt).join(',') + ')';
  if (typeof v === 'object') {
    const ks = Object.keys(v).sort();
    return '{' + ks.map(k => k + ':' + __fmt(v[k])).join(',') + '}';
  }
  return typeof v;
}
function __emit(tag, v) { console.log(tag + '=' + __fmt(v)); }
function __gcPulse(n) {
  let acc = null;
  for (let i = 0; i < n; i++) acc = { i, s: 's' + i, prev: acc };
  return acc ? acc.i : 0;
}
`;

// ---- Scenario generators ----------------------------------------------------

const EDGE_NUMS = [
  '0', '-0', '1', '-1', '2', '-2', '7', '-7', '42',
  '2147483647', '-2147483648', '2147483648', '-2147483649',
  '4294967295', '9007199254740991', '-9007199254740991',
  '0.5', '-0.5', '1.25', '-1.25', '1e-7', '-1e-7',
  'NaN', 'Infinity', '-Infinity',
];

function genNumericExpr(rng, vars, depth = 0) {
  if (depth >= 2 || rng.bool(0.35)) {
    return rng.bool(0.6) ? rng.pick(vars) : rng.pick(EDGE_NUMS);
  }
  const kind = rng.int(0, 6);
  const a = genNumericExpr(rng, vars, depth + 1);
  const b = genNumericExpr(rng, vars, depth + 1);
  switch (kind) {
    case 0: return `(${a} + ${b})`;
    case 1: return `(${a} - ${b})`;
    case 2: return `(${a} * ${b})`;
    case 3: return `((${a} | 0) ^ (${b} | 0))`;
    case 4: return `((${a} >>> 0) & (${b} | 0))`;
    case 5: return `Math.imul(${a}, ${b})`;
    default: return `(${b} === 0 ? (${a} | 0) : (${a} % ${b}))`;
  }
}

// 1. Numeric / int32 / float64 / NaN / -0 & bitwise stress with loop + PGO deopt
function genNumericScenario(rng, id, switchVar) {
  const n0 = rng.pick(EDGE_NUMS);
  const n1 = rng.pick(EDGE_NUMS);
  const n2 = rng.pick(EDGE_NUMS);
  const iters = rng.int(6, 18);
  const e1 = genNumericExpr(rng, ['a', 'b', 'c', 'i']);
  const e2 = genNumericExpr(rng, ['a', 'b', 'c', 'i']);
  const deoptVal = rng.pick(['"13"', '1.5', '-0', 'NaN', 'null', 'true', 'undefined']);
  return `
function num_${id}(a, b, c) {
  let acc = ${n0};
  let alt = ${n1};
  for (let i = 0; i < ${iters}; i++) {
    const x = ${e1};
    const y = ${e2};
    acc = (i & 1) ? (acc + (x | 0)) : (acc - (y | 0));
    if (Number.isNaN(x)) alt = alt + 1;
    else if (Object.is(x, -0)) alt = -alt;
    else alt = alt + (x > 0 ? 0.5 : -0.25);
    if (i === ${Math.floor(iters / 2)}) { a = (a | 0) + 1; }
  }
  return [acc, alt, Math.clz32(acc | 0), (acc >>> 1), -0 * (acc & 1)];
}
{
  const inA = ${switchVar} ? ${deoptVal} : ${n2};
  __emit('num_${id}', num_${id}(inA, ${n1}, ${n0}));
}
`;
}

// 2. Polymorphic objects, shape transitions, delete, prototype mutation, getters
function genObjectShapeScenario(rng, id, switchVar) {
  const deleteProp = rng.bool(0.6);
  const addGetter = rng.bool(0.7);
  const mutateProto = rng.bool(0.6);
  const k1 = rng.pick(['a', 'x', 'k']);
  const k2 = rng.pick(['b', 'y', 'v']);
  const k3 = rng.pick(['c', 'z', 'w']);
  const loops = rng.int(5, 12);
  return `
function readObj_${id}(o, extra) {
  let sum = 0;
  for (let i = 0; i < ${loops}; i++) {
    sum += (o.${k1} | 0) + ((o.${k2} ?? 3) | 0);
    if (o.${k3} !== undefined) sum ^= (o.${k3} | 0);
    if (i === 2 && extra) {
      ${deleteProp ? `delete o.${k2};` : `o.${k2} = i * 3;`}
      o.dyn_${id} = i + 11;
      __gcPulse(4);
    }
  }
  return [sum, o.${k1}, o.${k2}, o.${k3}, o.dyn_${id}];
}
{
  const protoA = { ${k3}: 17 };
  const protoB = { ${k3}: 99, ${k2}: -5 };
  const o1 = Object.create(protoA);
  o1.${k1} = ${rng.int(-10, 20)};
  o1.${k2} = ${rng.int(-10, 20)};
  const o2 = { ${k1}: 5, ${k2}: 9, ${k3}: 13 };
  let side = 0;
  if (${switchVar}) {
    ${addGetter ? `Object.defineProperty(o1, '${k2}', {
      configurable: true,
      enumerable: true,
      get() {
        side += 1;
        this.${k1} = (this.${k1} | 0) + side;
        if (side === 2) { ${mutateProto ? 'Object.setPrototypeOf(this, protoB);' : `this.${k3} = 41;`} }
        return side * 7;
      }
    });` : `o1.${k2} = '42';`}
  }
  __emit('obj_${id}_a', readObj_${id}(o1, ${switchVar}));
  __emit('obj_${id}_b', readObj_${id}(o2, !${switchVar}));
  __emit('obj_${id}_side', side);
}
`;
}

// 3. Closures, upvalues, loops, try/catch/finally, throwing across live state
function genClosureExceptionScenario(rng, id, switchVar) {
  const throwAt = rng.int(1, 5);
  const loops = rng.int(5, 9);
  const useFinallyReturn = rng.bool(0.35);
  return `
function clos_${id}(trigger) {
  const fns = [];
  let shared = ${rng.int(1, 9)};
  const log = [];
  for (let i = 0; i < ${loops}; i++) {
    let local = i * 3 + 1;
    fns.push((delta) => {
      shared += delta + i;
      local += delta;
      return [shared, local, i];
    });
  }
  function inner(idx) {
    let liveObj = { tag: idx, val: shared + idx };
    try {
      const r = fns[idx](trigger ? 2 : 1);
      __gcPulse(3);
      if (trigger && idx === ${throwAt}) {
        throw new Error('boom_' + idx + '_' + liveObj.val);
      }
      log.push(r[0] + r[1]);
      return liveObj.val + r[2];
    } catch (e) {
      shared += 100;
      log.push(e.message);
      return -liveObj.tag;
    } finally {
      shared += 1;
      liveObj.val += 5;
      ${useFinallyReturn ? 'if (idx === 0) return liveObj.val;' : ''}
    }
  }
  let total = 0;
  for (let i = 0; i < fns.length; i++) total += inner(i);
  return [total, shared, log];
}
__emit('clos_${id}', clos_${id}(${switchVar}));
`;
}

// 4. Arrays (holey/packed/splice/length) & TypedArray buffer aliasing
function genArrayTypedArrayScenario(rng, id, switchVar) {
  const len = rng.int(4, 8);
  const trunc = rng.int(1, len - 1);
  return `
function arr_${id}(flip) {
  const a = [];
  for (let i = 0; i < ${len}; i++) {
    if (i === 2 && flip) continue; // hole
    a[i] = i * 5 - 3;
  }
  const popped = a.pop();
  a.push(flip ? 'hi' : 99, ${rng.pick(['-0', 'NaN', '7', 'undefined'])});
  const spliced = a.splice(1, 2, 111, 222);
  a.length = ${trunc};
  const buf = new ArrayBuffer(32);
  const i32 = new Int32Array(buf);
  const f64 = new Float64Array(buf);
  const u8 = new Uint8Array(buf);
  f64[0] = flip ? -0 : 1.5;
  f64[1] = flip ? NaN : -123.75;
  i32[4] = ${rng.pick(['0x7fffffff', '-2147483648', '-1', '42'])};
  i32[5] = flip ? -1 : 0x12345678;
  __gcPulse(4);
  let sum = 0;
  for (let i = 0; i < 8; i++) sum = (sum + (i32[i] | 0)) | 0;
  return [a, popped, spliced, sum, u8[0], u8[7], i32[0], i32[1], f64[0], i32[99]];
}
__emit('arr_${id}', arr_${id}(${switchVar}));
`;
}

// 5. Classes, inheritance, super, default/rest/spread, destructuring + GC
function genClassCallScenario(rng, id, switchVar) {
  const initX = rng.int(-5, 15);
  return `
class Base_${id} {
  constructor(x = ${initX}, ...rest) {
    this.x = x;
    this.r = rest.length;
  }
  compute(k = 2) {
    return (this.x | 0) * k + this.r;
  }
}
class Sub_${id} extends Base_${id} {
  constructor(x, y = 7, ...rest) {
    super(x, ...rest);
    this.y = y;
  }
  compute(k) {
    const base = super.compute(k);
    __gcPulse(3);
    return base + (this.y | 0);
  }
}
{
  const args = ${switchVar} ? [undefined, 11, 1, 2, 3] : [4, 5, 6];
  const inst = new Sub_${id}(...args);
  const { x, y, missing = 33 } = inst;
  __emit('cls_${id}', [inst.compute(${switchVar} ? 3 : undefined), x, y, missing, inst.r]);
}
`;
}

// 6. Generator / iterator / destructuring + exceptions
function genGeneratorScenario(rng, id, switchVar) {
  const limit = rng.int(4, 7);
  return `
function* gen_${id}(n, fail) {
  let acc = 1;
  try {
    for (let i = 0; i < n; i++) {
      acc += i * 2;
      if (fail && i === 2) throw 'gen_err_' + acc;
      const sent = yield acc;
      if (sent !== undefined) acc += (sent | 0);
    }
    return acc + 100;
  } finally {
    acc += 7;
  }
}
{
  const out = [];
  const it = gen_${id}(${limit}, ${switchVar});
  try {
    let step = it.next();
    while (!step.done) {
      out.push(step.value);
      step = it.next(out.length);
    }
    out.push('ret:' + step.value);
  } catch (e) {
    out.push('caught:' + e);
  }
  __emit('gen_${id}', out);
}
`;
}

// 7. Switch fallthrough, for..in with property deletion, Map/Set + GC pressure
function genCollectionSwitchScenario(rng, id, switchVar) {
  const base = rng.int(1, 5);
  return `
function col_${id}(sw) {
  let acc = 0;
  const inputs = sw ? [0, -0, 1, '2', NaN, 3] : [0, 1, 2, 3];
  for (const x of inputs) {
    switch (x) {
      case 0: acc += ${base}; // intentional fallthrough
      case 1: acc += 10; break;
      case '2': acc += 200; break;
      case 2: acc += 20; break;
      default: acc += 1000;
    }
  }
  const obj = { p: 1, q: 2, r: 3, s: 4 };
  const keys = [];
  for (const k in obj) {
    keys.push(k + ':' + obj[k]);
    if (sw && k === 'p') {
      delete obj.r;
      obj.t = 9;
      __gcPulse(3);
    }
  }
  const m = new Map([['a', 1], ['b', 2], ['c', 3]]);
  const mOut = [];
  for (const [k, v] of m) {
    mOut.push(k + '=' + v);
    if (sw && k === 'a') { m.delete('b'); m.set('d', 4); }
  }
  return [acc, keys, mOut, m.size];
}
__emit('col_${id}', col_${id}(${switchVar}));
`;
}

// 8. Proxy traps + prototype accessor shadowing + BigInt/Number TypeError edge
function genProxyShadowScenario(rng, id, switchVar) {
  const k = rng.int(2, 9);
  return `
function prox_${id}(sw) {
  const proto = {};
  let getHits = 0;
  Object.defineProperty(proto, 'v', {
    configurable: true,
    enumerable: true,
    get() { getHits++; return this._base * ${k}; },
    set(nv) { this._base = (nv | 0) + 1; }
  });
  const inst = Object.create(proto);
  inst._base = 5;
  const target = { a: 10, b: 20 };
  const p = new Proxy(target, {
    get(t, prop, rcv) {
      if (prop === 'a') return (t.a | 0) + (sw ? 50 : 1);
      return Reflect.get(t, prop, rcv);
    },
    set(t, prop, val, rcv) {
      if (sw && prop === 'b') { t.a = (t.a | 0) + (val | 0); return true; }
      return Reflect.set(t, prop, val, rcv);
    }
  });
  const r1 = inst.v;
  inst.v = sw ? 12 : 7;
  if (sw) Object.defineProperty(inst, 'v', { value: 777, writable: true, enumerable: true, configurable: true });
  const r2 = inst.v;
  p.b = 3;
  __gcPulse(3);
  let bigErr = 'none';
  try {
    const bn = 10n + (sw ? 1 : 2n);
    bigErr = String(bn);
  } catch (e) {
    bigErr = e.name;
  }
  return [r1, r2, getHits, inst._base, p.a, p.b, bigErr];
}
__emit('prox_${id}', prox_${id}(${switchVar}));
`;
}

// Assemble a full program. When pgoSwitch is true, runs a training phase first
// (monomorphic shapes/types) and switches behavior on the final run based on
// process/Bronze args or a deterministic switch variable.
function generateProgram(seed, withSwitch) {
  const rng = new Rng(seed);
  const gens = [
    genNumericScenario,
    genObjectShapeScenario,
    genClosureExceptionScenario,
    genArrayTypedArrayScenario,
    genClassCallScenario,
    genGeneratorScenario,
    genCollectionSwitchScenario,
    genProxyShadowScenario,
  ];
  const count = rng.int(3, 5);
  const chunks = [
    `// Differential fuzz seed=${seed}`,
    PROLOGUE,
  ];
  if (withSwitch) {
    // Runs both arm=false (training) and arm=true (deopt) in one script when
    // RUN_PHASE is not set, or selects via __PHASE env/arg for PGO switch test.
    chunks.push(`
const __RAW_PHASE = (typeof Bronze !== 'undefined' && Bronze.getenv('DIFF_PHASE'))
  || (typeof process !== 'undefined' && process.env && process.env.DIFF_PHASE)
  || 'both';
const __PHASES = __RAW_PHASE === 'train' ? [false] : (__RAW_PHASE === 'switch' ? [true] : [false, true]);
for (const __SW of __PHASES) {
  __emit('phase', __SW ? 1 : 0);
`);
  } else {
    chunks.push('for (const __SW of [false, true]) {');
  }

  for (let i = 0; i < count; i++) {
    const g = rng.pick(gens);
    chunks.push(g(rng, i, '__SW'));
  }
  chunks.push('}\n');
  return chunks.join('\n');
}

// ---- Process runner & differential oracle -----------------------------------

function runCmd(cmd, args, opts = {}) {
  const res = spawnSync(cmd, args, {
    cwd: opts.cwd,
    env: { ...process.env, ...(opts.env || {}) },
    encoding: 'utf8',
    timeout: opts.timeoutMs || 30000,
    maxBuffer: 8 * 1024 * 1024,
  });
  return {
    status: res.status === null ? -1 : res.status,
    signal: res.signal || '',
    stdout: (res.stdout || '').replace(/\r\n/g, '\n'),
    stderr: (res.stderr || '').replace(/\r\n/g, '\n'),
    timedOut: res.error && res.error.code === 'ETIMEDOUT',
    error: res.error ? String(res.error.message || res.error) : '',
  };
}

function makeBronzeEnv(opts, extra = {}) {
  const env = { ...extra };
  if (opts.verify) {
    env.BRONZE_VERIFY = '1';
    env.BRASS_VERIFY_LIR = '1';
  }
  if (opts.gcStress) {
    env.BRONZE_GC_STRESS = '1';
    env.BRONZE_GC_POISON = '1';
    env.BRONZE_HEAP_VERIFY = '1';
  }
  return env;
}

function testSource(src, workDir, opts) {
  const srcPath = join(workDir, 'prog.js');
  writeFileSync(srcPath, src, 'utf8');

  // Ground truth: Node (V8)
  const nodeBoth = runCmd(process.execPath, [srcPath], {
    cwd: workDir,
    env: { DIFF_PHASE: 'both' },
    timeoutMs: opts.timeoutMs,
  });
  if (nodeBoth.status !== 0 || nodeBoth.timedOut) {
    return { skipped: true, reason: `node rc=${nodeBoth.status} ${nodeBoth.stderr.slice(0, 120)}` };
  }

  const bronzeEnv = makeBronzeEnv(opts);
  const failures = [];

  if (opts.modes.includes('run')) {
    const r = runCmd(opts.bronze, ['run', srcPath], {
      cwd: workDir,
      env: { ...bronzeEnv, DIFF_PHASE: 'both' },
      timeoutMs: opts.timeoutMs,
    });
    if (r.status !== 0 || r.timedOut || r.stdout !== nodeBoth.stdout) {
      failures.push({
        mode: 'run',
        expected: nodeBoth.stdout,
        actual: r.stdout,
        rc: r.status,
        signal: r.signal,
        stderr: r.stderr,
        timedOut: r.timedOut,
      });
    }
  }

  if (opts.modes.includes('aot')) {
    const exe = join(workDir, 'prog_aot' + (process.platform === 'win32' ? '.exe' : ''));
    const b = runCmd(opts.bronze, ['build', srcPath, '-o', exe], {
      cwd: workDir,
      env: bronzeEnv,
      timeoutMs: opts.timeoutMs,
    });
    if (b.status !== 0 || b.timedOut) {
      failures.push({ mode: 'aot-build', rc: b.status, signal: b.signal, stderr: b.stderr, expected: '', actual: '' });
    } else {
      const r = runCmd(exe, [], {
        cwd: workDir,
        env: { ...bronzeEnv, DIFF_PHASE: 'both' },
        timeoutMs: opts.timeoutMs,
      });
      if (r.status !== 0 || r.timedOut || r.stdout !== nodeBoth.stdout) {
        failures.push({
          mode: 'aot',
          expected: nodeBoth.stdout,
          actual: r.stdout,
          rc: r.status,
          signal: r.signal,
          stderr: r.stderr,
          timedOut: r.timedOut,
        });
      }
    }
  }

  if (opts.modes.includes('pgo')) {
    const nodeSwitch = runCmd(process.execPath, [srcPath], {
      cwd: workDir,
      env: { DIFF_PHASE: 'switch' },
      timeoutMs: opts.timeoutMs,
    });
    const tfb = join(workDir, 'prog.tfb');
    const hExe = join(workDir, 'prog_h' + (process.platform === 'win32' ? '.exe' : ''));
    const fExe = join(workDir, 'prog_f' + (process.platform === 'win32' ? '.exe' : ''));

    const hb = runCmd(opts.bronze, ['build', srcPath, '-o', hExe, '--harvest-out', tfb], {
      cwd: workDir,
      env: bronzeEnv,
      timeoutMs: opts.timeoutMs,
    });
    if (hb.status !== 0 || hb.timedOut) {
      failures.push({ mode: 'pgo-harvest-build', rc: hb.status, signal: hb.signal, stderr: hb.stderr, expected: '', actual: '' });
    } else {
      const hr = runCmd(hExe, [], {
        cwd: workDir,
        env: { ...bronzeEnv, DIFF_PHASE: 'train' },
        timeoutMs: opts.timeoutMs,
      });
      if (hr.status !== 0 || hr.timedOut || !existsSync(tfb)) {
        failures.push({ mode: 'pgo-harvest-run', rc: hr.status, signal: hr.signal, stderr: hr.stderr, expected: '', actual: '' });
      } else {
        const fb = runCmd(opts.bronze, ['build', srcPath, '-o', fExe, '--feedback-in', tfb], {
          cwd: workDir,
          env: bronzeEnv,
          timeoutMs: opts.timeoutMs,
        });
        if (fb.status !== 0 || fb.timedOut) {
          failures.push({ mode: 'pgo-feedback-build', rc: fb.status, signal: fb.signal, stderr: fb.stderr, expected: '', actual: '' });
        } else {
          const fr = runCmd(fExe, [], {
            cwd: workDir,
            env: { ...bronzeEnv, DIFF_PHASE: 'switch' },
            timeoutMs: opts.timeoutMs,
          });
          if (fr.status !== 0 || fr.timedOut || fr.stdout !== nodeSwitch.stdout) {
            failures.push({
              mode: 'pgo-switch',
              expected: nodeSwitch.stdout,
              actual: fr.stdout,
              rc: fr.status,
              signal: fr.signal,
              stderr: fr.stderr,
              timedOut: fr.timedOut,
            });
          }
        }
      }
    }
  }

  return { skipped: false, failures };
}

// Simple line-oriented delta minimizer for a failing test case.
function minimizeSource(src, targetMode, workDir, opts) {
  const minOpts = { ...opts, modes: [targetMode.startsWith('pgo') ? 'pgo' : (targetMode.startsWith('aot') ? 'aot' : 'run')] };
  let lines = src.split('\n');
  let changed = true;
  let guard = 0;
  while (changed && guard++ < 8) {
    changed = false;
    for (let step = Math.max(1, Math.floor(lines.length / 4)); step >= 1; step = Math.floor(step / 2)) {
      for (let i = 0; i < lines.length; i += step) {
        const cand = lines.slice(0, i).concat(lines.slice(i + step));
        const res = testSource(cand.join('\n'), workDir, minOpts);
        if (!res.skipped && res.failures.some(f => f.mode === targetMode)) {
          lines = cand;
          changed = true;
          i -= step;
        }
      }
    }
  }
  return lines.join('\n');
}

function firstDiffLine(expected, actual) {
  const el = expected.split('\n');
  const al = actual.split('\n');
  const n = Math.max(el.length, al.length);
  for (let i = 0; i < n; i++) {
    if (el[i] !== al[i]) {
      return `line ${i + 1}: expected ${JSON.stringify(el[i] ?? '<EOF>')} got ${JSON.stringify(al[i] ?? '<EOF>')}`;
    }
  }
  return 'output differs';
}

// ---- Main -------------------------------------------------------------------

const opts = parseArgs(process.argv.slice(2));
if (!existsSync(opts.bronze)) {
  console.error(`bronze binary not found: ${opts.bronze}`);
  process.exit(2);
}

const rootWork = mkdtempSync(join(tmpdir(), 'bronze-diff-fuzz-'));
if (opts.saveDir) mkdirSync(opts.saveDir, { recursive: true });

let passed = 0;
let skipped = 0;
const failedSeeds = [];

console.log(
  `bronze-diff-fuzz: count=${opts.count} seed=${opts.seed} modes=${opts.modes.join(',')} ` +
  `verify=${opts.verify ? 1 : 0} gc_stress=${opts.gcStress ? 1 : 0}`
);

for (let i = 0; i < opts.count; i++) {
  const seed = opts.seed + i;
  const caseDir = join(rootWork, `seed_${seed}`);
  mkdirSync(caseDir, { recursive: true });
  const src = generateProgram(seed, true);
  const res = testSource(src, caseDir, opts);
  if (res.skipped) {
    skipped++;
    continue;
  }
  if (res.failures.length === 0) {
    passed++;
    if (!opts.keepWork) rmSync(caseDir, { recursive: true, force: true });
    continue;
  }

  failedSeeds.push({ seed, failures: res.failures });
  for (const f of res.failures) {
    const why = f.timedOut
      ? 'timeout'
      : f.rc !== 0
        ? `rc=${f.rc} sig=${f.signal} ${f.stderr.trim().split('\n').slice(-2).join(' | ')}`
        : firstDiffLine(f.expected, f.actual);
    console.error(`FAIL seed=${seed} mode=${f.mode}: ${why}`);
  }
  if (opts.saveDir) {
    writeFileSync(join(opts.saveDir, `seed_${seed}.js`), src, 'utf8');
    if (opts.minimize && res.failures.length > 0) {
      const minDir = join(caseDir, 'min');
      mkdirSync(minDir, { recursive: true });
      const minSrc = minimizeSource(src, res.failures[0].mode, minDir, opts);
      writeFileSync(join(opts.saveDir, `seed_${seed}.min.js`), minSrc, 'utf8');
    }
  }
}

if (!opts.keepWork) rmSync(rootWork, { recursive: true, force: true });

console.log(`SUMMARY: passed=${passed} failed=${failedSeeds.length} skipped=${skipped}`);
process.exit(failedSeeds.length === 0 ? 0 : 1);
