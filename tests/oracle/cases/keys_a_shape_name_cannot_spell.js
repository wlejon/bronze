// Keys that cannot be told from the marks and commas a shape's name is written with: each read in a loop hot enough to be optimized.
function commas(v) {
    return { 'a, b': 'x', 'c,d': 'y', e: 'z', 'f, g, h': 'w', i: 1, j: 2, k: 3, l: 4, zero: v };
}
function marked(v) {
    return { '%n': 'text', '!w': v, '&a': 'also', plain: v + 1, zero: v + 2 };
}
function bare(v) {
    return { n: v * 0.5, w: v, a: 'also', plain: v + 1, zero: v + 2 };
}
function brace(v) {
    return { 'a{b': 'x', 'c}': 'y', zero: v };
}
function sum(make, key, turns) {
    const o = make(7), p = make(9);
    let s = 0;
    for (let i = 0; i < turns; i++) s += (i & 1 ? o : p).zero + 1 / 4;
    for (let i = 0; i < turns; i++) { o.zero = (o.zero + p.zero) % 1000; s += o.zero; }
    return s + ' ' + o[key] + ' ' + typeof o[key];
}
for (let round = 0; round < 40; round++) for (const [m, k] of [[commas, 'f, g, h'], [marked, '%n'], [bare, 'n'], [brace, 'c}']]) sum(m, k, 200);
console.log(sum(commas, 'f, g, h', 200000));
console.log(sum(marked, '%n', 200000));
console.log(sum(bare, 'n', 200000));
console.log(sum(brace, 'c}', 200000));
function percent(o) { return o['%n']; }
function nOf(o) { return o.n; }
let t = '';
for (let i = 0; i < 60000; i++) { const a = percent(marked(i)), b = nOf(bare(i)); if (i % 20000 === 0) t += a + b + ';'; }
console.log(t);
function bang(o, v) { o['!w'] = v; return o['!w']; }
let u = 0;
for (let i = 0; i < 60000; i++) u += bang(marked(1), i);
console.log(u);
