// `bronze test`, `bronze check --fix`, `bronze heap` and Bronze.heap, run as a
// person would: `bronze run tests/cli/tools.js`. Exits 1 when something fails.

const { fs, path, exe } = Bronze;
const folder = path.join(fs.tempDir(), 'bronze-tools-test');
fs.rm(folder);
fs.mkdir(folder);

let failed = 0;
const expect = (name, ok, output) => {
  console.log((ok ? 'ok    ' : 'FAIL  ') + name);
  if (ok) return;
  failed++;
  console.log(output);
};
const write = (name, text) => {
  const file = path.join(folder, name);
  fs.writeText(file, text);
  return file;
};
const bronze = (...args) => {
  const r = Bronze.exec([exe, ...args], { cwd: folder, timeoutMs: 120000 });
  return { status: r.status, stdout: r.stdout, all: r.stdout + r.stderr };
};

// ---- bronze test

write('sum.js', [
  'export function sum(list) {',
  '  let total = 0;',
  '  for (const n of list) total += n;',
  '  return total;',
  '}',
  'export function unused() {',
  '  return 1;',
  '}',
].join('\n') + '\n');
write('good.test.js', [
  "import test, { describe, it, mock } from 'node:test';",
  "import assert from 'node:assert/strict';",
  "import { sum } from './sum.js';",
  "test('adds', () => { assert.equal(sum([1, 2, 3]), 6); });",
  "describe('mocks', () => {",
  "  it('count calls', async () => {",
  '    const f = mock.fn(() => 7);',
  '    assert.equal(await f(1), 7);',
  '    assert.equal(f.mock.callCount(), 1);',
  '  });',
  '});',
  "test('later', { skip: true }, () => {});",
].join('\n') + '\n');
write('bad.test.js', [
  "import test from 'node:test';",
  "test('reads a name that is not there', () => {",
  '  const player = { velocity: 3 };',
  '  const speed = player.velocty;',
  '  speed.toFixed(1);',
  '});',
].join('\n') + '\n');

{
  const r = bronze('test', '--json', 'good.test.js');
  let report = {};
  try { report = JSON.parse(r.stdout); } catch { /* reported below */ }
  expect('test: passes', r.status === 0 && report.ok && report.passed >= 2 && report.skipped === 1, r.all);
}
{
  const r = bronze('test', '--json', '--coverage', 'good.test.js');
  let file;
  try { file = JSON.parse(r.stdout).coverage.find((c) => c.file.endsWith('sum.js')); } catch { /* reported below */ }
  expect('test: coverage', file && file.linesNotRun.includes(7) && !file.linesNotRun.includes(3) &&
         file.functionsNotCalled.some((f) => f.name === 'unused'), r.all);
}
{
  const r = bronze('test', 'bad.test.js');
  expect('test: fails', r.status === 1 && r.all.includes('reads a name that is not there'), r.all);
  expect('test: shows the value and where it was written',
         r.all.includes('speed = undefined') && r.all.includes('bad.test.js:4'), r.all);
}

// ---- bronze check --fix

{
  const file = write('bounds.js', 'const a = [1, 2];\nfor (let i = 0; i <= a.length; i++) console.log(a[i]);\n');
  const r = bronze('check', '--fix', 'bounds.js');
  expect('check --fix', r.status === 0 && fs.readText(file).includes('i < a.length'), r.all);
}

// ---- bronze check --against-tiers

write('steady.js', [
  'function area(w, h) { return w * h; }',
  'let total = 0;',
  'for (let i = 0; i < 200; i++) total += area(i, 0.5);',
  'console.log(total);',
].join('\n') + '\n');
{
  const r = bronze('check', '--against-tiers', '--json', 'steady.js');
  let report = {};
  try { report = JSON.parse(r.stdout); } catch { /* reported below */ }
  expect('check --against-tiers: agrees', r.status === 0 && report.ok && !report.files[0].notBuilt, r.all);
}
{
  write('clock.js', 'console.log(Date.now(), new Error().stack.length);\nfor (let t = Date.now(); Date.now() < t + 5;);\n');
  const r = bronze('check', '--against-tiers', '--no-build', 'clock.js');
  expect('check --against-tiers: says when a program does not repeat', r.status === 1 && r.all.includes('two interpreted runs'), r.all);
}
{
  write('random.js', 'console.log(Math.random());\n');
  const r = bronze('check', '--against-tiers', '--no-build', '--seeds', '3', 'random.js');
  expect('check --against-tiers: --seeds', r.status === 0, r.all);
}
{
  const r = bronze('test', '--tiers', '--json', 'good.test.js');
  expect('test --tiers', r.status === 0 && JSON.parse(r.stdout).ok, r.all);
}

// ---- a build on a harvest

{
  // The first `length` a program reads of a typed array finds out that its
  // prototypes are as they were made; its loop is as good as the next one.
  const loop = (name) => `function ${name}(a) { let s = 0; for (let i = 0; i < a.length; i++) s += a[i]; return s; }\n`;
  write('views.js', loop('first') + loop('second') +
    'const a = new Uint32Array(1000).fill(3);\nlet n = 0;\nfor (let k = 0; k < 200; k++) n += first(a);\nfor (let k = 0; k < 200; k++) n += second(a);\nconsole.log(n);\n');
  const program = path.join(folder, Bronze.platform === 'windows' ? 'views.exe' : 'views');
  const built = bronze('build', 'views.js', '-o', program, '--harvest-out', 'views.tfb');
  const ran = Bronze.exec([program], { cwd: folder, timeoutMs: 120000 });
  expect('harvest: the program runs', built.status === 0 && ran.status === 0 && ran.stdout.trim() === '1200000', built.all + ran.stdout + ran.stderr);
  for (const name of ['first', 'second']) {
    const il = bronze('inspect', 'views.js', '--fn', name, '--feedback-in', 'views.tfb', '--il').all.split(`func ${name}$spec(`)[1]?.split('\n}')[0];
    expect(`harvest: ${name} reads a view's length once`, il !== undefined && il.includes('typed.length') && !il.includes('prop.get'), String(il));
  }
}

// ---- the heap

{
  write('keeps.js', 'class Kept { constructor() { this.data = [1, 2, 3]; } }\nglobalThis.cache = [new Kept(), new Kept()];\n');
  const r = bronze('heap', '--json', '--limit', '1000', 'keeps.js');
  let group;
  try { group = JSON.parse(r.stdout.trim().split('\n').pop()).groups.find((g) => g.name.includes('Kept')); } catch { /* reported below */ }
  expect('heap: names what keeps an object', r.status === 0 && group && group.path.some((s) => s.via === '.cache'), r.all);
}
{
  class Leaked { constructor() { this.x = 1; } }
  const kept = [];
  const leaking = Bronze.heap.leaks(() => { kept.push(new Leaked()); }, { runs: 5 });
  expect('heap: finds a leak', leaking.groups.some((g) => g.name.includes('Leaked') && g.addedCount === 5), leaking.text);
  const clean = Bronze.heap.leaks(() => { new Leaked(); }, { runs: 5 });
  expect('heap: finds none', !clean.groups.some((g) => g.name.includes('Leaked')), clean.text);
}

fs.rm(folder);
if (failed) Bronze.exit(1);
