// `new` of a class whose shape has more than the four least inline slots, its
// size known only from the shape: each slot not yet written reads undefined,
// and what the objects beside it hold is left alone.
'use strict';
class C5 { constructor(i) { this.a = i; this.b = i; this.c = i; this.d = i; this.e = i; } }
class C6 { constructor(i) { this.a = i; this.b = i; this.c = i; this.d = i; this.e = i; this.f = [i]; } }
class C7 { constructor(i) { this.a = i; this.b = i; this.c = i; this.d = i; this.e = i; this.f = [i]; this.g = i; } }
class C12 { constructor(i) { this.a = i; this.b = i; this.c = i; this.d = i; this.e = i; this.f = [i]; this.g = i; this.h = i; this.i = i; this.j = i; this.k = i; this.l = { i }; } }
class C16 { constructor(i) { this.a = i; this.b = i; this.c = i; this.d = i; this.e = i; this.f = [i]; this.g = i; this.h = i; this.i = i; this.j = i; this.k = i; this.l = { i }; this.m = i; this.n = i; this.o = i; this.p = i; } }
class C17 { constructor(i) { this.a = i; this.b = i; this.c = i; this.d = i; this.e = i; this.f = [i]; this.g = i; this.h = i; this.i = i; this.j = i; this.k = i; this.l = { i }; this.m = i; this.n = i; this.o = i; this.p = i; this.q = i; } }

function sum(o) {
  let s = 0;
  for (const k in o) { const v = o[k]; s += typeof v === 'number' ? v : Array.isArray(v) ? v[0] : v.i; }
  return s;
}
// (Spread, so that the constructor is called and not read into the loop.)
function make(C, i, ...rest) { return new C(i, ...rest); }

for (const C of [C5, C6, C7, C12, C16, C17]) {
  let kept = [], total = 0;
  for (let i = 0; i < 30000; i++) {
    const o = i % 2 ? new C(i) : make(C, i);
    if (i % 100 === 0) kept.push(o);
  }
  for (const o of kept) total += sum(o);
  console.log(C.name, kept.length, total, Object.keys(kept[7]).length);
}

// The array's elements past a shortened length go, whatever length it had.
const long = [];
for (let i = 0; i < 200000; i++) long.push(i % 3 ? i : { i });
for (const n of [150000, 149999, 1000, 3, 0]) { long.length = n; console.log(long.length, n && typeof long[n - 1], long[n]); }
