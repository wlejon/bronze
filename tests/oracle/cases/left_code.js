// Code specialized on what its first calls did, met by something else: values
// that stop being whole numbers, receivers of another shape in the middle of a
// loop, an accessor that changes what the loop reads, an arm that throws.
function follow(x) {
    let held = 0, most = 0, sum = 0;
    for (let i = 0; i < x.length; i++) {
        const want = x[i] > 1 ? x[i] * 0.5 : 0;
        held = want + (held - want) * (want > held ? 0.25 : 0.75);
        if (held > most) most = held;
        sum += held;
    }
    return most.toFixed(6) + " " + sum.toFixed(6);
}
const quiet = new Float64Array(4000), loud = new Float64Array(4000);
for (let i = 1500; i < 4000; i++) quiet[i] = loud[i - 1500] = (i * 7919) % 13;
let last = "";
for (let k = 0; k < 150; k++) last = follow(k % 40 === 39 ? loud : quiet);
console.log(last, follow(loud));

function run(filters, n) {
    let out = 0;
    for (let i = 0; i < n; i++) {
        const dry = i & 7;
        for (const q of filters) {
            const b = q.b * q.y1 + q.c * q.y2 + q.a * dry;
            q.y2 = q.y1;
            q.y1 = b;
            out += b;
        }
    }
    return out;
}
const make = (b, c) => ({ b, c, a: 0.01, y1: 0, y2: 0 });
const other = (b, c) => ({ y2: 0, y1: 0, c, b, a: 0.01 });
const plain = () => [make(1.2, -0.5), make(0.8, -0.3)];
for (let k = 0; k < 60; k++) run(plain(), 500);
console.log(run(plain(), 3000).toFixed(9));
console.log(run([make(1.2, -0.5), other(1.2, -0.5), make(0.8, -0.3)], 3000).toFixed(9));

// The accessor takes the next filter's state away, and counts.
let asked = 0;
const later = make(0.8, -0.3);
const sly = { b: 0.5, c: 0.1, a: 1, y2: 0, get y1() { asked++; later.y1 = asked % 5; return 1; }, set y1(v) { later.y2 = v; } };
console.log(run([make(1.2, -0.5), sly, later], 700).toFixed(9), asked);

let left = 0;
const bad = { b: 1, c: 1, a: 1, y2: 0, get y1() { if (++left > 300) throw new Error("no more"); return 0.5; }, set y1(v) {} };
const good = make(0.9, -0.2);
try { run([good, bad], 5000); } catch (e) { console.log(e.message, left, good.y1.toFixed(9), good.y2.toFixed(9)); }

// A receiver that becomes another shape in the loop that reads it.
function drift(o, n) {
    let s = 0;
    for (let i = 0; i < n; i++) {
        o.x += o.vx; o.y += o.vy;
        if (o.x > 50) { o.vx = -o.vx; if (i === 1777) o.extra = i; }
        s += o.x * o.y;
    }
    return s;
}
for (let k = 0; k < 60; k++) drift({ x: 0, y: 1, vx: 0.75, vy: 0.5 }, 400);
const o = { x: 0, y: 1, vx: 0.75, vy: 0.5 };
console.log(drift(o, 3000).toFixed(6), JSON.stringify(o));
console.log(drift({ x: "1", y: 1, vx: 2, vy: 1 }, 6));
