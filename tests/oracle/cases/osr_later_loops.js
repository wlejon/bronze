// A function whose loops run one after another: the first is hot before the
// next has run, so its code hands the call back to the interpreter in between,
// and what the loop left behind goes with it.
const x = new Float32Array(3000).map((_, i) => Math.sin(i));
const say = (...v) => console.log(v.join(' '));

function numbers(x) {
    let peak = 0, at = -1;
    for (let i = 0; i < x.length; i++) if (x[i] > peak) { peak = x[i]; at = i; }
    let sum = 0;
    for (const v of x) sum += v * peak;
    for (let i = 0; i < x.length; i++) sum -= x[i] * 0.5;
    return [peak, at, sum];
}
for (let k = 0; k < 6; k++) say(...numbers(x));

// Values of every kind, made anew in the loop, so that a collection moves them.
function kinds(n) {
    let s = '', o = null, big = 1n, yes = false, f = null, un, d = -0;
    const kept = { n };
    for (let i = 0; i < n; i++) {
        s = 's' + i; o = { i, prev: s }; big = big * 3n % 1000003n; yes = !yes; f = () => i + s; un = i % 2 ? undefined : null; d = -d;
    }
    const mid = [s, o.i, o.prev, big, yes, f(), un, Object.is(d, -0), kept.n].join();
    let t = 0;
    for (let i = 0; i < n; i++) { t += o.i + f().length; kept[i % 5] = o; o = { i: o.i - 1, prev: o.prev }; }
    return mid + '|' + t + '|' + o.i + Object.keys(kept);
}
for (const n of [3000, 3001, 10, 3000]) say(kinds(n));

// In a try, with a finally, and out by a break, a return and a throw.
function leaves(n, how) {
    let a = 0, log = '';
    try {
        for (let i = 0; i < n; i++) { a += i % 3; if (how === 1 && i === n - 5) break; if (how === 2 && i === n - 5) return 'ret' + a; }
        log += a;
        for (let i = 0; i < n; i++) { a -= 0.5; if (how === 3 && i === n - 5) throw new Error('thrown ' + a); }
        for (const c of 'abc'.repeat(n / 3)) if (c === 'b') a++;
    } catch (e) { log += e.message; for (let i = 0; i < n; i++) a += 2; } finally { log += '.'; for (let i = 0; i < n; i++) a++; }
    return log + ' ' + a;
}
for (let k = 0; k < 3; k++) for (const how of [0, 1, 2, 3]) say(leaves(2999, how));

// Loops within loops, a later one that never runs, and one that gives nothing back.
function nested(n, more) {
    let c = 0;
    for (let i = 0; i < n; i++) for (let j = 0; j < 30; j++) c += i ^ j;
    if (more) for (let i = 0; i < n; i++) { let q = ''; for (let j = 0; j < 9; j++) q += j; c += q.length; }
    return c;
}
for (const m of [false, false, true, false, true]) say(nested(400, m));
let out = 0;
function nothing(n) { let w = 1; for (let i = 0; i < n; i++) w = (w * 5) % 1009; for (let i = 0; i < n; i++) out += w; }
for (let k = 0; k < 4; k++) say(nothing(2000), out);

// The first loop's values are of another kind the next time.
function changes(xs) { let v = xs[0]; for (let i = 0; i < 500; i++) v = v + xs[i % xs.length]; let r = v; for (let i = 0; i < 500; i++) r = typeof v === 'string' ? r : r + v; return String(r).slice(0, 24); }
for (const xs of [[1, 2], [0.5], ['a', 'b'], [1n], [1, 'z'], [3]]) say(changes(xs));

// A for-of in front of other loops: what it still needs past its end (whether
// it walks a view, an index) goes back to the frame as bare bools and integers.
function walks(list, rounds) {
    let sum = 0, at = 0;
    const big = rounds > 3;
    for (const x of list) { sum += x; at = (at + 1) | 0; }
    for (const x of list) if (big && x > 0) sum -= x * 0.5;
    for (let i = 0; i < rounds; i++) for (const x of list) sum += (x * i) % 3;
    for (const x of new Set(list)) { sum += x; if (x > 900) break; }
    return [sum, at, big].join();
}
const many = Array.from({ length: 20000 }, (_, i) => i % 1000);
console.log(walks(many, 6), walks(Float32Array.from(many), 2), walks(Int16Array.from(many), 5), walks([], 9), walks(new Set(many), 4));
