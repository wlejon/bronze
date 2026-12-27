// Loops inside async functions and generators, in every shape of what they read,
// leave behind and leave by: those that never suspend run as functions of their
// own (opt/core/outline_loops.h), which nothing here may show.
const out = [], say = (...a) => out.push(a.map((v) => typeof v === 'object' ? JSON.stringify(v) : String(v)).join(' '));
const tick = () => Promise.resolve();
async function none(a) { await tick(); for (let i = 0; i < a.length; i++) a[i] = a[i] * 2 + 1; await tick(); return a; }
async function one(a) { let s = 0; for (const v of a) s += v; await tick(); return s; }
async function several(a) { let lo = Infinity, hi = -Infinity, n = 0, name = ''; for (let i = 0; i < a.length; i++) { const v = a[i]; if (v < lo) lo = v; if (v > hi) hi = v; n++; name += v + ','; } await tick(); return [lo, hi, n, name]; }
async function breaks(a, x) { let at = -1; for (let i = 0; i < a.length; i++) if (a[i] === x) { at = i; break; } await tick(); return at; }
async function returns(a, x) { await tick(); for (let i = 0; i < a.length; i++) if (a[i] === x) return 'found ' + i; await tick(); return 'none'; }
async function returnsTwo(a, x) { let k = 7; for (let i = 0; i < a.length; i++) { if (a[i] === x) return ['x', i, k]; if (a[i] < 0) return ['neg', i, k]; k += a[i]; } await tick(); return k; }
async function throwsIn(a) { await tick(); let done = 0; for (let i = 0; i < a.length; i++) { if (a[i] > 3) throw new RangeError('big ' + a[i] + ' after ' + done); done++; } return done; }
async function caught(a) { let n = 0; try { for (let i = 0; i < a.length; i++) { n = i; a[i].x.y; } } catch (e) { await tick(); return [n, e.constructor.name]; } finally { n = -1; } return n; }
async function catchesInside(a) { let bad = 0, sum = 0; for (const v of a) { try { if (v === null) throw 1; sum += v.length; } catch { bad++; } finally { sum++; } } await tick(); return [bad, sum]; }
async function catchLeaves(a) { let n = 0; for (const v of a) { try { n += v.length; } catch (e) { return ['left', n]; } } await tick(); return ['all', n]; }
async function nested(n) { const m = []; for (let i = 0; i < n; i++) { const row = []; for (let j = 0; j < n; j++) row.push(i * j); m.push(row); } await tick(); return m; }
async function innerOnly(n) { let t = 0; for (let i = 0; i < n; i++) { let s = 0; for (let j = 0; j < i; j++) s += j; t += s; await tick(); } return t; }
async function labels(n) { let c = 0; outer: for (let i = 0; i < n; i++) { for (let j = 0; j < n; j++) { if (j === 2) continue outer; if (i === 3) break outer; c += i * 10 + j; } } await tick(); return c; }
async function closures(n) { const f = []; let shared = 0; for (let i = 0; i < n; i++) { f.push(() => i + shared); shared++; } await tick(); return f.map((g) => g()); }
async function whiles(n) { let s = ''; while (n > 0) { s = (n & 1) + s; n >>= 1; } do { s += '.'; } while (s.length < 8); await tick(); return s; }
const obj = { k: 3, async self(a) { let s = 0; for (const v of a) s += v * this.k; await tick(); return s + arguments.length; } };
class A { #p = 2; async priv(a) { let s = 0; for (const v of a) s += v * this.#p; await tick(); return s; } static async made(a) { const r = []; for (const v of a) r.push(new this(), v); await tick(); return r.length; } }
function* gen(n) { for (let r = 0; r < 3; r++) { let s = r; for (let i = 0; i < n; i++) s = s * 3 + i; const got = yield s; if (got) for (let i = 0; i < got; i++) s -= i; yield s; } return 'end'; }
async function* agen(a) { let s = 0; for (const v of a) s += v; yield s; for (let i = 0; i < 3; i++) yield i; }
async function empties() { for (let i = 0; i < 5; i++); await tick(); let i = 0; for (; i < 5; i++); return i; }
async function tdz() { const r = []; for (let i = 0; i < 2; i++) { try { r.push(q); } catch (e) { r.push(e.name); } let q = i; r.push(q); } await tick(); return r; }
async function args() { let s = 0; for (let i = 0; i < arguments.length; i++) s += arguments[i]; await tick(); return s; }
async function destr(a) { let s = 0; for (const { x, y = 5 } of a) s += x * y; await tick(); return s; }
async function mixed(n) { let i = 0, big = 1n, u, b = false; for (; i < n; i++) { big *= 3n; b = !b; if (i === 4) u = 'five'; } await tick(); return [i, big.toString(), b, u, typeof u]; }
async function iterClose(n) { let closed = 0; const it = { [Symbol.iterator]() { let k = 0; return { next: () => ({ value: k++, done: false }), return() { closed++; return {}; } }; } }; let s = 0; for (const v of it) { if (v > n) break; s += v; } await tick(); return [s, closed]; }
async function where(a) {
    await tick();
    for (let i = 0; i < a.length; i++) {
        if (a[i] === 2) throw new Error('here');
    }
}
let live = 0;
async function globals(n) { for (let i = 0; i < n; i++) live += i; await tick(); return live; }
async function all(r) {
    say('none', await none([1, 2, 3])); say('one', await one([1, 2.5, 3])); say('several', await several([4, -2, 9.5])); say('breaks', await breaks([5, 6, 7], 6), await breaks([5], 1));
    say('returns', await returns([5, 6, 7], 7), await returns([], 7)); say('two', await returnsTwo([1, 2, 3], 3), await returnsTwo([1, -2, 3], 3), await returnsTwo([1, 2], 3));
    say('throws', await throwsIn([1, 2]), await throwsIn([1, 9]).catch((e) => e.name + e.message)); say('caught', await caught([{ x: 1 }, { x: 2 }, {}]), await caught([{ x: 1 }]));
    say('inside', await catchesInside(['ab', null, 'c', undefined])); say('leaves', await catchLeaves(['ab', null]), await catchLeaves(['ab', 'c'])); say('nested', await nested(4)); say('inner', await innerOnly(6));
    say('labels', await labels(5)); say('closures', await closures(4)); say('whiles', await whiles(37)); say('self', await obj.self([1, 2])); say('priv', await new A().priv([1, 2]), await A.made([1, 2]));
    const g = gen(4); say('gen', [g.next(), g.next(3), g.next(), g.next(), g.next(2), g.next(), g.next()]); const ag = []; for await (const v of agen([1, 2, 3])) ag.push(v); say('agen', ag);
    say('empties', await empties()); say('tdz', await tdz()); say('args', await args(1, 2, 3)); say('destr', await destr([{ x: 1 }, { x: 2, y: 3 }])); say('mixed', await mixed(7), await mixed(2)); say('close', await iterClose(5)); say('globals', await globals(4));
    say('where', await where([1, 2]).catch((e) => e.stack.split('\n').filter((l) => /where/.test(l)).length));
}
const place = (e) => e.stack.split('\n')[1].trim().replace(/^at (?:(\w+) )?\(?.*?:(\d+):\d+\)?$/, (_, name, line) => `${name || 'unnamed'} at line ${line}`);
(async () => {
    for (let r = 0; r < 60; r++) { live = 0; out.length = 0; await all(r); }
    console.log(out.join('\n'));
    await where([2]).catch((e) => console.log(place(e)));
    await [async (a) => { for (const v of a) if (v === 2) throw new Error('here'); }][0]([2]).catch((e) => console.log(place(e)));
    // Hot, and with an arm long enough to be left to the frame: the loop's own end is not that arm's.
    for (let k = 0; k < 6; k++) await unlike(20000);
    console.log(await unlike(20000), await unlike(20000, 19999).catch((e) => e.message));
})();
async function unlike(n, at = -1) {
    const a = new Float32Array(2 * n).fill(0.5), l = new Float32Array(n).fill(0.5), r = new Float32Array(n).fill(0.5);
    let most = 0;
    if (at >= 0) l[at] = 3;
    for (let i = 0; i < n; i++) {
        most = Math.max(most, l[i], r[i]);
        if (a[2 * i] !== l[i]) throw new Error('at ' + i + ': ' + a[2 * i] + ', ' + a[2 * i + 1] + '; ' + l[i] + ', ' + r[i] + ' of ' + most);
    }
    return most;
}
