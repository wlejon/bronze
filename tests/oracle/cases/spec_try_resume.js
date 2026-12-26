// Guards inside a `try` (and a for-of, whose body is one): a leave from a
// protected block goes on in the generic code with the handler still there.
// Each function runs hot on one kind of value and then meets another.
const log = [];
const f32 = new Float32Array(64).map((_, i) => i * 0.5);
const f64 = new Float64Array(64).map((_, i) => i * 0.25);
const hot = (f) => { for (let i = 0; i < 400; i++) f(); };

// A failed guard in the loop, no throw.
function sumTry(x) { let s = 0; try { for (let k = 0; k < x.length; k++) s += x[k] * x[k]; } catch (e) { return 'caught ' + e.message; } return s; }
hot(() => sumTry(f32));
console.log(sumTry(f32), sumTry(f64), sumTry([1, 2, 3]), sumTry(['4', 5]), sumTry('678'), sumTry({ length: 2, 0: 3, 1: 4 }));
// ... and one in the generic code after it: the handler reads `s` as it was.
function sumKeep(x) { let s = 0, k = 0; try { for (; k < x.length; k++) s += x[k] * 2; } catch (e) { return [e.message.slice(0, 16), k, s].join(); } finally { log.push(k); } return s; }
hot(() => sumKeep(f32)); log.length = 0;
const trap = [1, 2, { valueOf() { throw new Error('valueOf'); } }, 4];
console.log(sumKeep(trap), sumKeep(f64), sumKeep([1n]), log.join());
console.log(sumKeep({ get length() { throw new Error('length'); } }));

// for-of closes its iterator once, whatever left the body.
function forOf(xs) { let s = 0; for (const x of xs) for (let k = 0; k < x.length; k++) s += x[k] * x[k]; return s; }
hot(() => forOf([f32, f32]));
let closed = 0;
const iter = (...v) => ({ [Symbol.iterator]() { let i = 0; return { next: () => ({ done: i >= v.length, value: v[i++] }), return() { closed++; return {}; } }; } });
console.log(forOf([f32, f64]), forOf(iter(f32, [1, 2])), closed);
try { forOf(iter(f32, trap)); } catch (e) { console.log(e.message, closed); }
try { forOf([f32, trap]); } catch (e) { console.log(e.message, closed); }

// An inlined callee whose own guard fails: what its generic code throws is
// caught by the CALLER's handler, once.
function get(o, k) { return o.v[k] * o.w; }
function callee(os) {
    let s = 0, caught = 0, fin = 0;
    for (let i = 0; i < os.length; i++) { try { s += get(os[i], 1); } catch (e) { caught++; s += 1000; } finally { fin++; } }
    return [s, caught, fin].join();
}
const good = { v: f32, w: 3 };
hot(() => callee([good, good, good]));
const thrower = { get v() { throw new Error('v'); }, w: 1 };
console.log(callee([good, good]), callee([good, thrower, good]), callee([good, null, good, { v: [1, '7'], w: 2 }]), callee([{ v: trap, w: 1 }, good, { v: [0, trap[2]], w: 1 }]));

// Two handlers deep, rethrown, with a return from the finally's try.
function deep(a, b) {
    let path = '';
    try {
        try { path += a.x + 1; path += b.x * 2; } catch (e) { path += 'i'; a.x.y.z; } finally { path += 'f'; }
        path += b.x + a.x;
    } catch (e) { path += 'o' + e.constructor.name; }
    return path;
}
hot(() => deep({ x: 1 }, { x: 2 }));
console.log(deep({ x: 1 }, { x: 2 }), deep({ x: 1.5 }, { x: 'q' }), deep({ x: 1 }, null), deep(null, { x: 2 }), deep({ y: 0, x: 3 }, { x: 4n }), deep({ x: 1 }, { get x() { throw 1; } }));

// The exception's own value, live past the handler block into speculated code.
function after(o) { let e2 = null; try { if (o.n > 2) throw o; o.n += 1; } catch (e) { e2 = e; } let t = 0; for (let i = 0; i < 4; i++) t += (e2 === null ? o : e2).n * i; return t; }
hot(() => { after({ n: 1 }); after({ n: 3 }); });
console.log(after({ n: 1 }), after({ n: 3 }), after({ n: '3' }), after({ n: 2.5 }), after({ m: 1, n: 7 }));

// Writes before the failing guard happen once.
function writes(o, x) { try { for (let i = 0; i < x.length; i++) { o.count++; o.sum += x[i]; } } catch (e) { o.err = e.message; } return o; }
hot(() => writes({ count: 0, sum: 0 }, f64));
console.log(JSON.stringify([writes({ count: 0, sum: 0 }, f64), writes({ count: 0, sum: 0 }, [1, 'a', 2]), writes({ count: 0, sum: 0 }, trap), writes({ sum: 0, count: 5 }, f32)]));

// What a handler may read of the bindings its `try` assigns, and what it may not.
const boom = (at, k) => { if (k === at) throw new Error('at ' + k); return k; };
function leavesReading(n, at) { let s = 0; try { for (let i = 0; i < n; i++) s += boom(at, i); } catch (e) { return -s; } return s; }
function leavesBlind(n, at) { let s = 0, last; try { for (let i = 0; i < n; i++) { s += boom(at, i); last = i; } } catch (e) { return e.message; } return s + ':' + last; }
function inClosure(n, at) { let s = 0; try { for (let i = 0; i < n; i++) s += boom(at, i); } catch (e) { return (() => s)(); } return s; }
function falls(n, at) { let s = 0; try { for (let i = 0; i < n; i++) s += boom(at, i); } catch (e) { s = s * 10; } return s; }
function goesOn(n, at) { let s = 0; for (let i = 0; i < n; i++) { try { s += 1; boom(at, i); s += 1; } catch (e) { continue; } } return s; }
function outerSees(n, at) { let s = 0; try { try { for (let i = 0; i < n; i++) s += boom(at, i); } catch (e) { throw new Error('again'); } s += 0.5; } catch (e) { return e.message + s; } return s; }
function finallySees(n, at) { let s = 0; try { for (let i = 0; i < n; i++) s += boom(at, i); } catch (e) { return 'c' + s; } finally { log.push(s); } return s; }
function shadowed(n, at) { let s = 7, r = ''; try { let s = 0; for (let i = 0; i < n; i++) s += boom(at, i); r += s; { let s = 'in'; s += 'ner'; r += s; } } catch (e) { return r + s; } return r + s; }
function param(n) { let s = 0; for (let i = 0; i < n; i++) { try { throw i; } catch (e) { e += 0.5; s += e; } } return s; }
function pattern(at) { try { throw { a: at, b: [1, 2] }; } catch ({ a, b: [c, d = a] }) { a += c; try { a += d; throw a; } catch (e) { return [a, e, d].join(); } } }
function hoisted(n, at) { try { var v = 1; for (var i = 0; i < n; i++) v += boom(at, i); } catch (e) { return [e.message, v, i].join(); } return [v, i].join(); }
function* gen(n, at) { let s = 0; try { for (let i = 0; i < n; i++) { s += boom(at, i); yield s; } } catch (e) { yield 'caught ' + e.message; return s; } return s; }
function retry(n) { let s = 0, tries = 0; for (;;) { tries++; let step = 0; try { for (step = 0; step < n; step++) { s++; if (tries < 3 && step === tries) throw 0; } break; } catch (e) { s += step * 100; } } return [s, tries].join(); }
const all = [leavesReading, leavesBlind, inClosure, falls, goesOn, outerSees, finallySees, shadowed, param, pattern, hoisted, (n, at) => [...gen(n, at)].join(), retry];
const seen = [];
for (const f of all) { hot(() => f(5, -1)); seen.push(f(5, -1), f(5, 3)); }
console.log(seen.join(' | '), log.slice(-1).join());
class Base { constructor(v) { if (v === 2) throw new Error('base'); this.v = v; } }
class Derived extends Base { constructor(v) { try { super(v); } catch (e) { super(9); } this.w = this.v + 1; } }
console.log(new Derived(1).w, new Derived(2).w);

// A disposal is a handler too.
function disposing(xs) { let s = 0, x; for (x of xs) { using d = { [Symbol.dispose]() { log.push('d' + x); } }; let y = x; y += 1; s += y; } return s + ':' + x; }
hot(() => disposing([1, 2, 3])); log.length = 0;
console.log(disposing([1, 2, 3]), log.join());

// What the body assigned is there after the statement, however the catch leaves.
const leaves = [
    (f) => { let o; try { o = f(); } catch (e) { throw e; } return o; },
    (f) => { var o; try { o = f(); o += 1; } catch (e) { const m = /x/.test(e.message) ? 'x' : 'y'; throw new Error(m); } if (o === undefined) return 'lost'; return o; },
    (f) => { let o = 0; try { o = f(); } catch (e) { if (e.message === 'x') throw e; else throw new Error('other'); } return o; },
    (f) => { let o = 0; try { o = f(); } catch (e) { if (e.message === 'x') return 'x'; else return 'other'; } return o; },
    (f) => { let o = 0; try { o = f(); if (o > 90) throw new Error('big'); } catch (e) { { throw new Error(e.message + o); } } return o; },
    (f) => { let o = 0; for (let i = 0; i < 3; i++) { try { o += f(); } catch (e) { if (i < 2) continue; throw e; } } return o; },
    (f) => { let o = 0; try { try { o = f(); } catch (e) { throw new Error('in ' + e.message); } o++; } catch (e) { return e.message + o; } return o; },
    (f) => { let o = 0; try { o = f(); } catch (e) { throw e; } finally { o += 2; } return o; },
    (f) => { let o = 1; try { o = f(); return o; } catch (e) { throw new Error('all leave ' + o); } },
    (f) => { let o = 1; try { throw f(); } catch (e) { o = e; } return o; },
];
const outcome = (g, f) => { try { return String(g(f)); } catch (e) { return 'threw ' + e.message; } };
for (const g of leaves) {
    hot(() => outcome(g, () => 5));
    console.log(outcome(g, () => 5), outcome(g, () => 'five'), outcome(g, () => 99), outcome(g, () => { throw new Error('x'); }), outcome(g, () => { throw new Error('z'); }));
}

// A `finally` a `return` or a `break` runs from inside a loop sees the names and
// the loops around its `try`, not those the jump leaves.
let r=[];
function a(){for(let i=0;i<3;i++){r.push('i'+i);try{for(let k=0;k<3;k++){r.push('k'+k);return 9;}}finally{r.push('f');break;}}return 1;}
r.push(a());console.log(r.join());r=[];
function b(){for(let i=0;i<3;i++){r.push('i'+i);try{for(let k=0;k<3;k++){r.push('k'+k);return 9;}}finally{continue;}}return 2;}
r.push(b());console.log(r.join());r=[];
function c(){const k='outer';for(const i of [1,2]){try{for(const k of [7,8]){const g=()=>k;r.push(g());if(i<2)break;return k;}}finally{r.push(k+i);const h=()=>k;r.push(h());}}}
r.push(c());console.log(r.join());

// Generators: a `return` in a `try` in a loop, and the two ways on from a `yield`
// whose `finally` binds a name the rest of the function reads.
function* earlyGen() { let a = 1, b = 0.5; for (let k = 0; k < 3; k++) { try { return a + b; } catch (e) {} } }
function* goesOnGen(q) { let a = 3; try { q(); } catch (e) { yield a; if (a + q > 2) throw e; } finally { for (let k = 0; k < 3; k++) { let a = q[k % 4]; r.push(k); } } }
for (let j = 0; j < 100; j++) { const it = earlyGen(), s = j % 2 ? it.return(j) : it.next(); if (j > 97) console.log(s.value, s.done); }
r = [];
for (const how of ['next', 'return', 'throw']) { const it = goesOnGen(1); console.log(it.next().value, outcome(() => it[how](7).value), r.length); }
function* innerGen() { yield 1; yield 2; return 5; }
function* delegates(q) { let a = 3; const l = []; try { q(); } catch (e) { const v = yield* innerGen(); if (a + q > 2) l.push(a, v); } finally { for (let k = 0; k < 3; k++) { let a = k; l.push(a); } } return l.join(); }
for (const how of ['next', 'return', 'throw']) { const it = delegates(1); it.next(); console.log(how, outcome(() => { let s = it[how](9); while (!s.done) s = it.next(); return s.value; })); }
