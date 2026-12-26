// for-of over a typed array is walked by index where its iterator is the
// intrinsic one, and by that iterator's rules wherever they show.
const say = (...v) => console.log(...v.map(String));
const kinds = [Int8Array, Uint8Array, Uint8ClampedArray, Int16Array, Uint16Array, Int32Array, Uint32Array, Float32Array, Float64Array, BigInt64Array, BigUint64Array];
const all = (x) => { const out = []; for (const v of x) out.push(v); return out.join(); };
for (let round = 0; round < 3; round++) {
    for (const K of kinds) say(K.name, all(K.name.startsWith('Big') ? K.of(-1n, 2n) : K.of(-1, 2.5, 300)), all(new K(0)));
}

// A peak, a sum, out by a break, a return, a continue and a throw.
const wave = Float32Array.from({ length: 5000 }, (_, i) => Math.sin(i));
const peak = (x) => { let p = 0; for (const v of x) p = Math.max(p, Math.abs(v)); return p; };
const sum = (x) => { let s = 0; for (const v of x) s += v; return s; };
const until = (x, n) => { let c = 0; for (const v of x) { if (v < 0) continue; if (c === n) break; c++; } return c; };
const find = (x, w) => { for (const v of x) if (v > w) return v; return -1; };
const caught = (x) => { let c = 0; try { for (const v of x) { c++; if (v < -0.9) throw c; } } catch (e) { return 'at ' + e; } finally { c = 0; } };
for (let k = 0; k < 60; k++) { peak(wave); sum(wave); until(wave, 9000); find(wave, 2); caught(wave); }
say(peak(wave), sum(wave), until(wave, 40), find(wave, 0.99), caught(wave));

// Written while it is walked; closures over the element.
const w = Int32Array.of(1, 2, 3, 4), fs = [];
for (const v of w) { w[3] += v; w[0] = 9; fs.push(() => v); }
say(w.join(), fs.map((f) => f()).join());
say(peak([1, -5, 2]), sum(new Set([1, 2, 3])), sum([1, , 2]), sum((function* () { yield 4; yield 5; })()));

// A class of its own, and a view with a name of its own.
class Twice extends Uint8Array { *[Symbol.iterator]() { for (let i = 0; i < this.length; i++) yield this[i] * 2; } }
class Same extends Uint8Array {}
say(sum(Twice.of(1, 2, 3)), sum(Same.of(1, 2, 3)));
const named = Uint8Array.of(1, 2, 3); named.extra = 1; say(sum(named));
const own = Uint8Array.of(1, 2, 3); own[Symbol.iterator] = function* () { yield 40; }; say(sum(own));

// A buffer that goes, shrinks or grows under the walk.
const tryIt = (f) => { try { return f(); } catch (e) { return e.constructor.name; } };
const gone = (x, at) => { let c = 0; for (const v of x) if (++c === at) structuredClone(x.buffer, { transfer: [x.buffer] }); return c; };
for (let k = 0; k < 3; k++) say(tryIt(() => gone(new Uint8Array(5), 2)), tryIt(() => gone(new Uint8Array(5), 9)), tryIt(() => gone(new Uint8Array(5), 5)));
const dead = new Uint8Array(4); structuredClone(dead.buffer, { transfer: [dead.buffer] });
say(tryIt(() => sum(dead)));
const resize = (fixed, to) => { const b = new ArrayBuffer(4, { maxByteLength: 8 }), x = fixed ? new Uint8Array(b, 0, 4) : new Uint8Array(b); let c = 0; for (const v of x) if (++c === 2) b.resize(to); return c; };
say(tryIt(() => resize(false, 3)), tryIt(() => resize(false, 8)), tryIt(() => resize(true, 3)), tryIt(() => resize(false, 0)));
