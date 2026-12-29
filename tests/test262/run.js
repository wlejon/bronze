// test262, the ECMAScript conformance suite, through `bronze run`.
//
//   bronze run tests/test262/run.js -- [path ...] [--suite DIR] [--bronze PATH]
//       [--jobs N] [--every N] [--timeout SEC] [--work DIR] [--out FILE]
//       [--compare FILE] [--list]
//
// A path names tests under the suite's test/ folder (`language/expressions`);
// with none, everything but intl402 and staging. --every N takes each Nth
// test. --out writes one line per run, `<result> <mode> <path> <why>`;
// --compare reads such a file and prints what passes and fails differently.
// The suite is a checkout of github.com/tc39/test262, by default beside
// bronze's own.
//
// Each test is a process, so a realm, of its own. A script test is one file of
// classic scripts (`bronze run --classic=<marker>`): the host's bindings, the
// harness files, the test. It runs twice, sloppy and strict, unless its flags
// say otherwise. A module test, and a script that imports, runs in a folder
// with copies of the fixtures it names.
//
// Results: pass; fail; timeout; crash (a process that ended by a signal or an
// exception code); frozen (below); skip, with the reason: a test of something
// this host does not have (another realm, agents, IsHTMLDDA) or of a proposal.
//
// Some failures are how bronze is meant to work. The built-in objects are
// read-only, which is what lets the compiler call them directly and lets
// compartments share them: a test that replaces, deletes or redefines one of
// their properties fails, and one that replaces a method and then walks an
// endless iterator times out. A failure whose message says that is the reason,
// or of a test whose text changes a built-in, is counted as frozen.

const fs = Bronze.fs;
const path = Bronze.path;
// The property whose assignment stands between two scripts of a file
// (`--classic=<name>`); each script has a Directive Prologue of its own.
const MARKER = '__test262Script';

const rawArgs = Bronze.args.slice();
function takeOption(name, fallback) {
  const i = rawArgs.indexOf(name);
  if (i < 0) return fallback;
  if (i + 1 >= rawArgs.length) {
    console.error('missing value for ' + name);
    Bronze.exit(2);
  }
  return rawArgs.splice(i, 2)[1];
}
function takeFlag(name) {
  const i = rawArgs.indexOf(name);
  if (i >= 0) rawArgs.splice(i, 1);
  return i >= 0;
}

const suite = path.resolve(takeOption('--suite', path.join(Bronze.cwd(), '..', 'test262')));
const bronzePath = path.resolve(takeOption('--bronze', Bronze.exe));
const jobs = Math.max(1, Number(takeOption('--jobs', Math.min(Bronze.cpuCount(), 12))) | 0);
const every = Math.max(1, Number(takeOption('--every', 1)) | 0);
const timeoutMs = 1000 * Number(takeOption('--timeout', 20));
const work = path.resolve(takeOption('--work', path.join(fs.tempDir(), 'bronze-test262')));
const outPath = takeOption('--out', '');
const comparePath = takeOption('--compare', '');
const listFailures = takeFlag('--list');
const roots = rawArgs.length > 0 ? rawArgs : ['language', 'built-ins', 'annexB'];
if (!fs.isDir(path.join(suite, 'harness'))) {
  console.error('no test262 checkout at ' + suite + ' (--suite DIR)');
  Bronze.exit(2);
}

// ---- What a test says of itself ---------------------------------------------

function listField(meta, name) {
  const inline = new RegExp('^' + name + ':\\s*\\[([^\\]]*)\\]', 'm').exec(meta);
  if (inline) return inline[1].split(',').map(s => s.trim()).filter(Boolean);
  const block = new RegExp('^' + name + ':[ \\t]*\\r?\\n((?:[ \\t]*-[^\\n]*\\n?)+)', 'm').exec(meta);
  if (!block) return [];
  return block[1].split('\n').map(s => s.replace(/^\s*-\s*/, '').trim()).filter(Boolean);
}

function readMeta(text) {
  const begin = text.indexOf('/*---');
  const end = text.indexOf('---*/', begin);
  const meta = begin >= 0 && end >= 0 ? text.slice(begin + 5, end).replace(/\r\n?/g, '\n') : '';
  const negative = /^negative:\s*\n((?:[ \t]+[^\n]*\n?)+)/m.exec(meta);
  const field = name => (new RegExp('^\\s+' + name + ':\\s*(\\S+)', 'm').exec(negative[1]) || [])[1];
  return {
    flags: new Set(listField(meta, 'flags')),
    features: listField(meta, 'features'),
    includes: listField(meta, 'includes'),
    negative: negative ? { phase: field('phase'), type: field('type') } : null,
  };
}

// features.txt lists the proposals first, then "## Standard language features".
const proposals = new Set(
  fs.readText(path.join(suite, 'features.txt')).split('## Standard language features')[0]
    .split('\n').map(l => l.replace(/#.*/, '').trim()).filter(Boolean));

function skipReason(text, meta) {
  const proposal = meta.features.find(f => proposals.has(f));
  if (proposal) return 'proposal ' + proposal;
  if (text.includes('createRealm') || meta.features.includes('cross-realm')) return 'needs another realm';
  if (text.includes('$262.agent') || meta.includes.includes('atomicsHelper.js')) return 'needs agents';
  if (meta.features.includes('caller')) return 'an extension outside the standard';
  if (meta.features.includes('IsHTMLDDA')) return 'needs IsHTMLDDA';
  if (text.includes('AbstractModuleSource')) return 'needs AbstractModuleSource';
  if (meta.flags.has('CanBlockIsFalse')) return 'needs an agent that can not block';
  return null;
}

// ---- The files a test is run as ---------------------------------------------

// `evalScript` is an indirect eval, which differs from a script in what its
// top-level let, const and class leave behind.
const HOST = `
(function (global, log) {
  function define(name, value) {
    Object.defineProperty(global, name, { value: value, writable: true, enumerable: false, configurable: true });
  }
  define('print', function print(s) { log(String(s)); });
  define('$262', {
    global: global,
    evalScript: function (source) { return (0, eval)(source); },
    detachArrayBuffer: function (buffer) { buffer.transfer(); return null; },
    gc: function () { throw new Error('no gc() in this host'); },
  });
  delete global.Bronze;
})(globalThis, console.log);
`;

const harnessTexts = new Map();
function harness(name) {
  if (!harnessTexts.has(name)) harnessTexts.set(name, fs.readText(path.join(suite, 'harness', name)));
  return harnessTexts.get(name);
}

function preludeScripts(meta) {
  if (meta.flags.has('raw')) return [];
  const names = ['assert.js', 'sta.js'];
  if (meta.flags.has('async')) names.push('doneprintHandle.js');
  return [HOST, ...names.concat(meta.includes).map(harness)];
}

// Copies into `dir` every file beside the test that it, or one it names, names.
function copyFixtures(testPath, text, dir) {
  const from = path.dirname(testPath);
  const seen = new Set([path.basename(testPath)]);
  const queue = [text];
  while (queue.length > 0) {
    for (const m of queue.pop().matchAll(/['"`]\.\/([^'"`\n]+)['"`]/g)) {
      const name = m[1];
      const source = path.join(from, name);
      if (seen.has(name) || !fs.isFile(source)) continue;
      seen.add(name);
      const fixture = fs.readText(source);
      fs.mkdir(path.dirname(path.join(dir, name)));
      fs.writeText(path.join(dir, name), fixture);
      queue.push(fixture);
    }
  }
}

// Writes a run's files under `dir` and answers the command.
function prepare(run, dir) {
  const { file, text, meta, mode } = run;
  const testPath = path.join(suite, 'test', file);
  const imports = mode === 'module' || /\bimport\b/.test(text);
  if (imports) {
    fs.rm(dir);
    fs.mkdir(dir);
    copyFixtures(testPath, text, dir);
  }
  const main = path.join(dir, imports ? path.basename(testPath) : 'test.js');
  if (mode === 'module') {
    const scripts = preludeScripts(meta);
    if (scripts.length === 0) {
      fs.writeText(main, text);
    } else {
      // Imported first, so evaluated before anything the test imports; its
      // scripts are the realm's, by indirect eval.
      fs.writeText(path.join(dir, '__harness.js'),
        scripts.map(s => '(0, eval)(' + JSON.stringify(s) + ');').join('\n'));
      fs.writeText(main, 'import "./__harness.js"; ' + text);
    }
    return [bronzePath, 'run', main];
  }
  const test = mode === 'strict' ? '"use strict";\n' + text : text;
  fs.writeText(main, preludeScripts(meta).concat([test]).join('\nglobalThis.' + MARKER + ' = 0;\n'));
  return [bronzePath, 'run', '--classic=' + MARKER, main];
}

// ---- What a run came to -----------------------------------------------------

function firstLine(s) {
  return (s.split('\n').find(l => l.trim()) || '').trim();
}

// What a test of the built-ins says when it finds them read-only: the
// harness's complaint of a descriptor, or the error of the write. An array's
// `length` and elements and a RegExp's `lastIndex` are not a built-in's.
const FROZEN = [
  /descriptor should be (?:writable|configurable)/,
  /desc\.(?:writable|configurable) Expected SameValue\(«false», «true»\)/,
  /Built-in objects must be extensible/,
  /to have (?:writable|configurable):true/,
  /^(?:Uncaught )?TypeError: Cannot (?:define property, object is not extensible|assign to read only property|delete property)/,
  /^(?:Uncaught )?TypeError: Cannot redefine property: (?!length\b|lastIndex\b|\d)/,
];
// "Object.isFrozen returns false for all built-in objects", and the like.
const ASKS_IF_FROZEN = new RegExp('built-ins/(?:' +
  'Object/is(?:Frozen/15\\.2\\.3\\.12-3|Sealed/15\\.2\\.3\\.11-4|Extensible/15\\.2\\.3\\.13-2)-\\d+|' +
  'Temporal/.*/(?:prop-desc|extensible)|ThrowTypeError/extensible)\\.js$');
// A test that writes to a built-in to see something else, which it then does
// not. In sloppy code the write says nothing, so the test's text is asked.
const BUILTIN = '(?:Object|Function|Array|String|Boolean|Number|BigInt|Symbol|Math|JSON|Reflect|Atomics|Date|RegExp|' +
  'Promise|Proxy|Map|Set|WeakMap|WeakSet|WeakRef|FinalizationRegistry|Iterator|ArrayBuffer|SharedArrayBuffer|DataView|' +
  'TypedArray|TA|ThrowTypeError|\\w*Error|(?:Big)?(?:Int|Uint|Float)\\d+(?:Clamped)?Array|' +
  '\\w*(?:Iterator|Generator|Function)Proto(?:type)?)(?:\\.prototype)?';
const CHANGES_BUILTIN = [
  new RegExp('(?:^|[^.\\w\'"])' + BUILTIN + '(?:\\.\\w+|\\[[^\\]\\n]+\\])\\s*=[^=>]', 'm'),
  new RegExp('(?:defineProperty|defineProperties|setPrototypeOf|assign|__define[GS]etter__)\\(\\s*' + BUILTIN + '\\s*,'),
  new RegExp('delete\\s+' + BUILTIN + '[.[]'),
];
function changesBuiltin(run) {
  const code = run.text.replace(/\/\*[\s\S]*?\*\//g, '').replace(/^\s*\/\/.*$/gm, '');
  return CHANGES_BUILTIN.some(re => re.test(code));
}
function readOnlyBuiltin(run, why) {
  if (run.meta.negative) return false;
  if (/(?:^|\/)built-ins\//.test(run.file) && (ASKS_IF_FROZEN.test(run.file) || FROZEN.some(re => re.test(why)))) return true;
  return /TypeError: Cannot assign to read only property 'toString'/.test(why) || changesBuiltin(run);
}

function judge(run, r) {
  const { meta } = run;
  if (r.timedOut) return ['timeout', ''];
  const said = firstLine(r.stderr);
  if (r.status !== 0 && r.status !== 1) return ['crash', 'status ' + r.status + ' ' + said];
  if (meta.negative) {
    const { type, phase } = meta.negative;
    if (r.status === 0) return ['fail', 'no ' + type + ' (' + phase + ')'];
    // An error that is no Error is printed as the object it is.
    const got = /^(?:Uncaught |Unhandled promise rejection: )?(\w+)(?=:|$)/.exec(said);
    const right = type === 'Test262Error' ? said.startsWith('Uncaught {') : got !== null && got[1] === type;
    return right ? ['pass', ''] : ['fail', 'not ' + type + ' (' + phase + '): ' + said];
  }
  // A rejection the test leaves is the program's exit status and not the test's
  // failure.
  if (r.status !== 0 && !said.startsWith('Unhandled promise rejection: ')) return ['fail', said];
  if (meta.flags.has('async')) {
    const failure = r.stdout.split('\n').find(l => l.startsWith('Test262:AsyncTestFailure'));
    if (failure) return ['fail', failure.trim()];
    if (!r.stdout.includes('Test262:AsyncTestComplete')) return ['fail', '$DONE was not called'];
  }
  return ['pass', ''];
}

// ---- The tests --------------------------------------------------------------

function collect(rel, out) {
  const full = path.join(suite, 'test', rel);
  if (fs.isFile(full)) {
    if (rel.endsWith('.js') && !rel.includes('_FIXTURE')) out.push(rel);
    return;
  }
  if (!fs.isDir(full)) {
    console.error('no test or folder ' + full);
    Bronze.exit(2);
  }
  for (const name of fs.listDir(full).sort()) {
    const child = rel + '/' + name;
    if (name.endsWith('.js')) {
      if (!name.includes('_FIXTURE')) out.push(child);
    } else if (fs.isDir(path.join(suite, 'test', child))) {
      collect(child, out);
    }
  }
}

let files = [];
for (const root of roots) collect(root.replace(/\\/g, '/').replace(/\/$/, ''), files);
files = files.filter((_, i) => i % every === 0);

const results = [];  // { file, mode, result, why }
let nextFile = 0;
const queued = [];

// The next run to make, reading tests as they are reached.
function nextRun() {
  while (queued.length === 0) {
    if (nextFile >= files.length) return null;
    const file = files[nextFile++];
    const text = fs.readText(path.join(suite, 'test', file));
    const meta = readMeta(text);
    const skip = skipReason(text, meta);
    if (skip !== null) {
      results.push({ file, mode: '-', result: 'skip', why: skip });
      continue;
    }
    let modes = ['sloppy', 'strict'];
    if (meta.flags.has('module')) modes = ['module'];
    else if (meta.flags.has('raw') || meta.flags.has('noStrict')) modes = ['sloppy'];
    else if (meta.flags.has('onlyStrict')) modes = ['strict'];
    for (const mode of modes) queued.push({ file, text, meta, mode });
  }
  return queued.shift();
}

const running = new Map();
function start(slot) {
  const run = nextRun();
  if (run === null) return;
  const dir = path.join(work, 'slot' + slot);
  const cmd = prepare(run, dir);
  running.set(Bronze.spawn(cmd, { cwd: dir, timeoutMs }), { run, slot });
}

fs.rm(work);
for (let slot = 0; slot < jobs; slot++) {
  fs.mkdir(path.join(work, 'slot' + slot));
  start(slot);
}
let done = 0;
while (running.size > 0) {
  const ev = Bronze.waitAny();
  if (!ev) break;
  const { run, slot } = running.get(ev.id);
  running.delete(ev.id);
  const [judged, why] = judge(run, ev);
  const result = judged === 'fail' && readOnlyBuiltin(run, why) ? 'frozen' : judged;
  results.push({ file: run.file, mode: run.mode, result, why });
  if (++done % 5000 === 0) console.error(done + ' runs, ' + nextFile + '/' + files.length + ' tests');
  start(slot);
}
fs.rm(work);

// ---- The report -------------------------------------------------------------

const order = (a, b) => (a < b ? -1 : a > b ? 1 : 0);
results.sort((a, b) => order(a.file, b.file) || order(a.mode, b.mode));
const lineOf = r => r.result + ' ' + r.mode + ' ' + r.file + (r.why ? ' ' + r.why.slice(0, 300) : '');
if (outPath) fs.writeText(outPath, results.map(lineOf).join('\n') + '\n');

if (listFailures) {
  for (const r of results) if (r.result !== 'pass' && r.result !== 'skip') console.log(lineOf(r));
}

const groups = new Map();
function count(group, r) {
  if (!groups.has(group)) groups.set(group, { pass: 0, fail: 0, frozen: 0, timeout: 0, crash: 0, skip: 0 });
  groups.get(group)[r.result]++;
}
for (const r of results) {
  count(r.file.split('/').slice(0, 2).join('/'), r);
  count('all', r);
}
console.log('  pass%   pass   fail frozen timeout crash   skip');
for (const [name, g] of groups) {
  if (name === 'all') continue;
  report(name, g);
}
if (groups.has('all')) report('all', groups.get('all'));
function report(name, g) {
  const ran = g.pass + g.fail + g.frozen + g.timeout + g.crash;
  const pct = ran === 0 ? '-' : (100 * g.pass / ran).toFixed(1);
  console.log([pct.padStart(7), String(g.pass).padStart(6), String(g.fail).padStart(6),
    String(g.frozen).padStart(6), String(g.timeout).padStart(7), String(g.crash).padStart(5), String(g.skip).padStart(6), ' ' + name].join(' '));
}

if (comparePath) {
  const before = new Map();
  for (const line of fs.readText(comparePath).split('\n')) {
    const [result, mode, file] = line.split(' ');
    if (file) before.set(mode + ' ' + file, result);
  }
  let better = 0;
  let worse = 0;
  for (const r of results) {
    const was = before.get(r.mode + ' ' + r.file);
    if (was === undefined || was === r.result) continue;
    if (r.result === 'pass') better++;
    else if (was === 'pass') {
      worse++;
      console.log('now ' + lineOf(r));
    }
  }
  console.log(better + ' pass that did not, ' + worse + ' do not that did');
  Bronze.exit(worse > 0 ? 1 : 0);
}
