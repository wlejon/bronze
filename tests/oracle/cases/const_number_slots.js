const t = (f) => { try { return String(f()); } catch (e) { return e.constructor.name + ': ' + e.message; } };
console.log(t(() => early()));
function early() { return LATE + 1; }
const LATE = 41, HALF = LATE / 2, NEG = -0, MIX = HALF * 2 - 1 % 3;
let moving = 5; const FROM = moving + 1, STR = '5' + 1, BIG = 3n, NAN = 0 / 0;
console.log(t(early), t(() => HALF), t(() => Object.is(NEG, -0)), t(() => MIX), t(() => FROM), t(() => STR), t(() => BIG ** 2n), t(() => NAN), t(() => typeof LATE), t(() => LATE.toFixed(1)), t(() => `${LATE}`));
console.log(t(() => { LATE = 3; }), t(() => { LATE++; }), t(() => LATE));
{ const LATE = 'inner'; console.log(t(() => LATE)); }
console.log(t(() => { const f = () => Q; const r = t(f); const Q = 7; return r + ' ' + f(); }));
for (const k of [0, 1]) switch (k) { case 0: { const g = () => k; console.log(g()); } default: const Z = 9; console.log((() => Z + k)()); }
console.log(t(() => { switch (1) { case 0: const W = 1; case 1: return (() => W)(); } }));
function outer(n) { const N = 512, wrap = (k) => ((k % N) + N) % N; return wrap(n); }
console.log(outer(-1), outer(513), outer(0.5), outer('7'));
class C { static s = LATE; m() { return HALF; } } console.log(C.s, new C().m());
function* gen() { const G = 4; yield (() => G)(); yield G; } console.log([...gen()].join());
