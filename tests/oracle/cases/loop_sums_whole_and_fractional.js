// Sums of whole numbers beside one of fractions in the same loop: each keeps its own additions
// once the loop's copy for the types it has seen is what runs.
function histogram(z) { const y = new Uint32Array(256); for (let i = 0; i < z.length; i++) y[i] += z[i]; return { y }; }
function moments(z) {
    const { y } = histogram(z);
    let n = 0, sum = 0, sq = 0;
    for (let i = 0; i < 256; i++) { n += y[i]; sum += y[i] * i; sq += y[i] * i * i; }
    return [n, sum, sq].join();
}
function halves(z) {
    const { y } = histogram(z);
    let n = 0, half = 0;
    for (let i = 0; i < 256; i++) { half += y[i] * 0.5; n += y[i]; }
    return [n, half].join();
}
const a = new Uint32Array(256);
a[0] = 50; a[1] = 3; a[200] = 60; a[255] = 7;
const seen = new Set();
for (let k = 0; k < 300; k++) seen.add(moments(a) + ' ' + halves(a));
console.log([...seen].join(' | '));
