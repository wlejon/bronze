// `of` is a name wherever no for-of header stands before it, and a name is divided.
const of = 12, d2 = 4, on = 3;
console.log(of / d2, on * of / d2, (of / 2) / 3);
let half = of / 2 / 3; half += of / 6; console.log(half);
const f = (of) => of / 2; console.log(f(8) / 2);
console.log([of / 4, of / 3].length, `${of / 4}`, { of }.of / 6);

// In the header it is not, and a regular expression may follow.
for (const m of /[ab]/g[Symbol.matchAll]('cab')) console.log(m[0]);
let k; for (k of /x(y)/.exec('xy')) console.log(k);
for (const [c] of /(z)/.exec('z')) console.log(c);
const o = {}; for (o.p of /q/.exec('q')) console.log(o.p);
for (const { length } of /ww/.exec('ww')) console.log(length);
for (const of of [1, 2]) console.log(of / 2);
