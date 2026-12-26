const t = (f) => { try { return String(f()); } catch (e) { return e.constructor.name + ": " + e.message.replace(/ \(the.*/, (m) => m.includes("'**'") ? "" : m); } };
let y = 5, o = { valueOf() { return 7; } }, big = 5n, n = 0; const h = { get v() { n++; return 3; } };
console.log(t(() => big ** 2), t(() => big ** 2n), t(() => o ** 2), t(() => '4' ** 2), t(() => undefined ** 2), t(() => null ** 2), t(() => Symbol() ** 2), t(() => (y **= 2)), t(() => (h.v ** 2) + ':' + n), t(() => (-3) ** 2), Object.is((-0) ** 2, 0), t(() => 1e200 ** 2), t(() => big ** 3), t(() => '2' ** '3'), t(() => 2 ** 0.5), t(() => ({}) ** 2), t(() => true ** 2));
let log = ''; const loud = { valueOf() { log += 'v'; return 6; } }, lies = { valueOf: () => 2n };
console.log(t(() => loud ** 2), log, t(() => lies ** 2), t(() => { let z = 2n; z **= 2; return z; }), t(() => { let z = '3'; z **= 2; return z; }), Object.is((() => { const m = [-0]; return m[0] ** 2; })(), 0));
