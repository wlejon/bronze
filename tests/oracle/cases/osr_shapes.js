// One call of each, long enough to be entered at its loop halfway (opt/core/osr_entry.h):
// what a loop carries, and every way out of it.
const N = 60000; const out = [];
const T = (name, f, ...a) => { let r; try { r = f(...a); } catch (e) { r = 'threw ' + e.message; } out.push(name + ' ' + (Object.is(r, -0) ? '-0' : typeof r === 'object' ? JSON.stringify(r) : String(r))); };
T('nest', () => { let s = 0; for (let a = 0; a < 7; a++) { const k = a * 3; let t = 1; for (let b = 0; b < N; b++) { t = (t * 7 + b + k) % 1000003; } s += t * (a + 1) + k; } return s; });
T('three', () => { let s = 0; for (let a = 0; a < 9; a++) { const p = [a]; for (let b = 0; b < 30; b++) { const q = p[0] + b; for (let c = 0; c < 900; c++) s = (s + q * c) | 0; p[0] ^= b; } } return s; });
T('int then double', () => { let s = 0; for (let i = 0; i < N * 3; i++) { if (i === N) s += 0.5; if (i === 2 * N) s *= 1.25; s += i & 3; } return s; });
T('number then string', () => { let s = 0; for (let i = 0; i < N; i++) { if (i === N - 5) s = 'x' + s; s += 1; } return s; });
T('counter turns double', () => { let i = 0, n = 0; while (i < N) { i += n > N / 2 ? 0.5 : 1; n++; } return n + ':' + i; });
T('minus zero', () => { let z = 0; for (let i = 0; i < N; i++) z = i % 2 ? -0 : 0; return z; });
T('minus zero live', () => { let z = -0, s = 0; for (let i = 0; i < N; i++) s += i; return s > 0 ? z : 1; });
T('nan', () => { let x = NaN, c = 0; for (let i = 0; i < N; i++) { if (x !== x) c++; if (i === 50000) x = 1; } return c; });
T('overflow', () => { let s = 1; for (let i = 0; i < N; i++) s = s * 3 + i; return s; });
T('big int range', () => { let s = 2147483000; for (let i = 0; i < N; i++) s += 1; return s; });
T('uint', () => { let s = 0; for (let i = 0; i < N; i++) s = (s * 1664525 + 1013904223) >>> 0; return s; });
T('try in loop', () => { let s = 0, c = 0; for (let i = 0; i < N; i++) { try { if (i % 97 === 0) throw new Error('e' + i); s += i; } catch (e) { c += e.message.length; } finally { s ^= 1; } } return s + ':' + c; });
T('loop in try', () => { let s = 0; try { for (let i = 0; i < N; i++) { s += i; if (i === N - 3) null.x; } } catch (e) { return 'caught ' + s; } return s; });
T('throws out', () => { let s = 0; for (let i = 0; i < N; i++) { s += i; if (i === N - 3) throw new Error('at ' + s); } return s; });
T('closures', () => { const f = []; for (let i = 0; i < N; i++) { if (i % 10000 === 0) f.push(() => i * 2); } return f.map(g => g()); });
T('captured sum', () => { let s = 0; const add = x => { s += x; }; for (let i = 0; i < N; i++) add(i & 7); return s; });
T('labels', () => { let c = 0; outer: for (let a = 0; a < 400; a++) { for (let b = 0; b < 400; b++) { if (b === a) continue outer; if (a + b === 700) break outer; c += b; } } return c; });
T('switch', () => { let a = 0, b = 0, c = ''; for (let i = 0; i < N; i++) { switch (i % 5) { case 0: a++; break; case 1: b += a; case 2: b ^= 3; break; case 3: if (i % 9999 === 3) c += i; break; default: a ^= 1; } } return [a, b, c]; });
T('objects', () => { let head = null; let n = 0; for (let i = 0; i < N; i++) { head = { v: i, next: i % 100 ? head : null }; n += head.v & 1; } let k = 0; for (let p = head; p; p = p.next) k += p.v; return n + ':' + k; });
T('polymorphic', () => { let s = 0; const os = [{ a: 1 }, { b: 2, a: 3 }, { c: 1, b: 2, a: 5 }]; for (let i = 0; i < N; i++) s += os[i % (i < 30000 ? 1 : 3)].a; return s; });
T('array grows', () => { const a = []; for (let i = 0; i < N; i++) { a.push(i * 1.5); if (a.length > 1000) a.length = 10; } return a.length + ':' + a[a.length - 1]; });
T('holes', () => { const a = [1, , 3]; let u = 0; for (let i = 0; i < N; i++) if (a[i % 4] === undefined) u++; return u; });
T('typed', () => { const a = new Float32Array(1000), b = new Uint8Array(1000); for (let i = 0; i < N; i++) { a[i % 1000] += i * 0.1; b[i % 1001] = i; } return a[7] + ':' + b[999]; });
T('strings', () => { let s = ''; let h = 0; for (let i = 0; i < N; i++) { s += String.fromCharCode(97 + i % 26); if (s.length > 50) { h = (h * 31 + s.charCodeAt(i % 50)) | 0; s = s.slice(25); } } return h + s; });
T('dynamic this', function () { this.n = 0; for (let i = 0; i < N; i++) this.n += i % 3; return this.n; }.bind({}));
T('arguments', function () { let s = 0; for (let i = 0; i < N; i++) s += arguments[i % arguments.length]; return s; }, 1, 2, 3.5);
T('rest', (...r) => { let s = 0; for (let i = 0; i < N; i++) s += r[i % r.length] | 0; return s; }, 4, '5', null);
T('params', (a, b, c = 9) => { let s = a; for (let i = 0; i < N; i++) { s += b; b = -b; a = c; } return s + ':' + a + ':' + b; }, 1, 2);
T('recursion', () => { const f = (d) => { let s = d; for (let i = 0; i < 4000; i++) { s = (s * 5 + i) % 10007; if (d && i === 3999) s += f(d - 1); } return s; }; return f(20); });
T('do while', () => { let i = 0, s = 0; do { s += i; i += 3; } while (i < N * 2); return s; });
T('for of', () => { let s = 0; for (const x of Array.from({ length: N }, (_, i) => i % 11)) s += x * x; return s; });
T('for in', () => { const o = {}; for (let i = 0; i < 300; i++) o['k' + i] = i; let s = 0; for (let r = 0; r < 60; r++) for (const k in o) s += o[k]; return s; });
T('bigint', () => { let s = 1n; for (let i = 0; i < 20000; i++) s = (s * 7n + BigInt(i)) % 1000000007n; return s; });
T('booleans', () => { let f = false, c = 0; for (let i = 0; i < N; i++) { f = !f; if (f && i % 3) c++; } return f + ':' + c; });
T('undefined becomes', () => { let u; let c = 0; for (let i = 0; i < N; i++) { if (u === undefined) c++; if (i === 40000) u = i; } return c + ':' + u; });
T('two loops', () => { let a = 0; for (let i = 0; i < N; i++) a += i; let b = 0; for (let i = 0; i < N; i++) b += a % (i + 1); return b; });
T('swap', () => { let a = 1, b = 2, c = 3; for (let i = 0; i < N; i++) { const t = a; a = b; b = c + (i & 1); c = t; } return [a, b, c]; });
T('outer defined late', () => { let keep = 0, s = 0; for (let a = 0; a < 6; a++) { let last = keep; for (let b = 0; b < N / 2; b++) { s = (s + last + b) | 0; keep = b ^ a; } last = keep + 1; s ^= last; } return s + ':' + keep; });
T('getter setter', () => { const o = { _v: 0, get v() { return this._v; }, set v(x) { this._v = x & 1023; } }; for (let i = 0; i < N; i++) o.v += 3; return o.v; });
T('delete', () => { const o = { a: 1 }; let c = 0; for (let i = 0; i < N; i++) { if (i % 2) delete o.a; else o.a = i; if ('a' in o) c++; } return c; });
T('nested fn', () => { let s = 0; for (let i = 0; i < 3000; i++) { s += (function (n) { let t = 0; for (let j = 0; j < 40; j++) t += j * n; return t; })(i); } return s; });
class V { constructor(x) { this.x = x; } add(o) { return new V((this.x + o.x) % 1009); } static of(x) { return new V(x); } }
T('classes', () => { let v = V.of(1); const w = V.of(3); for (let i = 0; i < N; i++) v = v.add(w); return v.x; });
T('destructure', () => { let [a, b] = [1, 1]; for (let i = 0; i < N; i++) [a, b] = [b, (a + b) % 9973]; return a + ':' + b; });
let top = 0, topd = 0.5; for (let i = 0; i < N * 2; i++) { top = (top * 31 + i) | 0; topd = topd * 0.999 + i; }
out.push('top ' + top + ':' + topd);
{ const seen = new Map(); let miss = 0; for (let i = 0; i < N; i++) { const k = 'k' + (i % 500); if (!seen.has(k)) { miss++; seen.set(k, i); } } out.push('top map ' + miss + ':' + seen.size); }
for (const l of out) console.log(l);
out.length = 0;
T('of in try', () => { let s = 0, c = 0; for (const x of Array.from({ length: N }, (_, i) => i)) { try { if (x % 1001 === 0) throw x; s += x; } catch (e) { c += e; } } return s + ':' + c; });
T('of break', () => { let n = 0; const it = { [Symbol.iterator]() { let i = 0; return { next() { return { value: i++, done: false }; }, return() { n += 1000000; return {}; } }; } }; for (const x of it) { if (x > N) break; n += 1; } return n; });
T('of throws', () => { let n = 0; const it = { [Symbol.iterator]() { let i = 0; return { next() { return { value: i++, done: false }; }, return() { n += 1000000; return {}; } }; } }; try { for (const x of it) { if (x > N) throw new Error('stop'); n += 1; } } catch (e) { return n + e.message; } });
T('of nested', () => { let s = 0; const a = Array.from({ length: 200 }, (_, i) => i); for (const x of a) { let k = x; for (const y of a) { s += k * y; k ^= y; } s += k; } return s; });
T('try outer var', () => { let s = 0, log = 0; for (let a = 0; a < 5; a++) { let m = a; try { for (let i = 0; i < N; i++) { m = (m * 3 + i) % 7919; if (a === 3 && i === 40000) throw m; } s += m; } catch (e) { log = e * 100 + a + m; } finally { s += a; } } return s + ':' + log; });
T('map entries', () => { const m = new Map(); for (let i = 0; i < 3000; i++) m.set(i, i * 2); let s = 0; for (let r = 0; r < 20; r++) for (const [k, v] of m) s += k * v + r; return s; });
T('return in finally loop', () => { let s = 0; for (let i = 0; i < N; i++) { try { s += i; if (i === 50000) return 'at ' + s; } finally { s -= 1; } } return s; });
for (const l of out) console.log(l);
// Who called whom, for a throw from code entered halfway: each function once.
function boom(i) { if (i > 59990) throw new Error('at ' + i); return i & 3; }
function outer() { let s = 0; for (let i = 0; i < N; i++) s += boom(i); return s; }
function deep() { let s = 0; for (let i = 0; i < N; i++) { s += i; if (i === N - 1) s += outer(); } return s; }
try { deep(); } catch (e) { console.log(e.stack.match(/at [a-z]+ /g).slice(0, 3).join('')); }
