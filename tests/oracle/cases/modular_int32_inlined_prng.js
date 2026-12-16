// A returned closure, known at its call site, inlined twice before a loop and
// again inside it: mulberry32's `s = (s + K) >>> 0` in each copy is a modular
// int32 tree whose leaf is the previous copy's `ushr %c, 0`, and `%c` is a
// `to.int32` another tree folds. The re-emitted leaf must use the fold's
// replacement (narrowModularInt32Trees once replaced uses before inserting
// its new instructions, so the copy kept a use of the removed conversion).
function seededRandom(seed) {
    let s = (seed >>> 0) || 1;
    return function rand() {
        s = (s + 0x6D2B79F5) >>> 0;
        let t = s;
        t = Math.imul(t ^ (t >>> 15), t | 1);
        t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
        return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
}

function gen(seed) {
    const rng = seededRandom(seed);
    const phase = rng() * Math.PI * 2;
    const narrowRows = [3 + (rng() * 4 | 0), 12 + (rng() * 5 | 0)];
    let acc = phase;
    for (let y = 0; y < 24; y++) {
        let w = 2;
        if (narrowRows.includes(y)) w = 1;
        else if (rng() < 0.30) w = 3;
        acc += ((w - 1) >> 1) + Math.round(16 + 3.4 * Math.sin(y * 0.34 + phase) + (rng() - 0.5) * 1.4);
    }
    return acc;
}

let total = 0;
for (let k = 0; k < 3000; k++) total += gen(k);
console.log(total.toFixed(6));
