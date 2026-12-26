// State a loop reads and writes through a closure's variables is carried in
// registers while the loop runs, and an index or a wrapped integer travels as
// an int32. What a program can see must stay as it was: the variables after a
// break, a throw or a change of kind, two closures on one variable, a call that
// looks at the state from outside.

const ROUNDS = 3000;

function lcg(seed) {
    let s = seed;
    return () => {
        s = (Math.imul(s, 1664525) + 1013904223) | 0;
        return (s >>> 0) / 4294967296;
    };
}

function mixer() {
    let a = 0, b = 1, count = 0, last = null;
    return {
        run(n, stop) {
            for (let i = 0; i < n; i++) {
                a = a * 0.5 + i;
                b = b + a * 0.25;
                count++;
                if (i === stop) break;
            }
            return a;
        },
        throwAt(n, at) {
            for (let i = 0; i < n; i++) {
                count += 2;
                a += 1;
                if (i === at) throw new Error("at " + i);
            }
        },
        caught(n, at) {
            let seen = 0;
            for (let i = 0; i < n; i++) {
                try {
                    count++;
                    if (i % at === 0) throw i;
                    a++;
                } catch (e) {
                    seen += e;
                }
            }
            return seen;
        },
        nested(n) {
            for (let i = 0; i < n; i++) {
                for (let j = 0; j < 7; j++) {
                    a = (a + j) % 101;
                    if (j === 5) continue;
                    b = a - b;
                }
                count += a;
            }
        },
        kinds(n, turn) {
            for (let i = 0; i < n; i++) {
                last = i < turn ? i : i === turn ? "s" : last + "x".slice(i & 1);
                if (typeof last === "string" && last.length > 20) last = i;
            }
        },
        watched(n, every) {
            let sum = 0;
            for (let i = 0; i < n; i++) {
                a += 1;
                if (i % every === 0) {
                    sum += peek();
                    poke(i);
                }
            }
            return sum;
        },
        state: () => [a, b, count, last],
    };
    function peek() { return a; }
    function poke(v) { a = a - v; b = v; }
}

for (let round = 0; round < 4; round++) {
    const m = mixer();
    m.run(ROUNDS, -1);
    m.run(ROUNDS, 1700);
    try { m.throwAt(ROUNDS, 1234); } catch (e) { console.log(e.message, m.state().join()); }
    console.log(m.caught(ROUNDS, 100), m.state().join());
    m.nested(ROUNDS);
    m.kinds(ROUNDS, 2000);
    console.log(m.state().join());
    console.log(m.watched(ROUNDS, 300), m.state().join());
    const next = lcg(round);
    let total = 0;
    for (let i = 0; i < ROUNDS; i++) total += next();
    console.log(total);
}

// A variable not yet initialized is still an error at the first read.
function early(n) {
    const add = () => { for (let i = 0; i < n; i++) later += i; return later; };
    let caught = "";
    try { add(); } catch (e) { caught = e.name; }
    let later = 5;
    return caught + add();
}
for (let i = 0; i < 40; i++) if (i % 13 === 0) console.log(early(200));

// Integers: past 2^31, negative zero, and a value only read as an int32.
function wrap(n, step) {
    let h = 0, f = 0;
    for (let i = 0; i < n; i++) {
        h = (h * 31 + i) | 0;
        f = f + step;
        h ^= f;
    }
    return [h, f];
}
console.log(wrap(ROUNDS, 1).join(), wrap(ROUNDS, 1e6).join(), wrap(ROUNDS, 0.5).join(), wrap(ROUNDS, 1e300).join());
const signs = [0, -0, NaN, 3, -3, Infinity, -Infinity];
let shown = "";
for (const x of signs) {
    for (const y of signs) {
        const lo = Math.min(x, y, 1), hi = Math.max(-1, x, y, -2);
        shown += (Object.is(lo, -0) ? "-0" : lo) + "/" + (Object.is(hi, -0) ? "-0" : hi) + " ";
    }
}
console.log(shown);
let order = "";
const at = (n) => ({ valueOf() { order += n; return n; } });
console.log(Math.max(at(1), at(3), at(2)), Math.min(at(1), at(3), at(2), at(0)), order);

// The walk of an array sees what the body does to it.
function walk(a, grow) {
    let n = 0;
    for (const v of a) {
        n += v;
        if (n === grow) a.push(1000);
        if (v === 7) a.length = 3;
    }
    return n;
}
for (let i = 0; i < 300; i++) walk([1, 2, 3], 3);
console.log(walk([1, 2, 3], 3), walk([1, 7, 3, 4, 5], -1), walk([1, 2, , 4], -1), walk(new Set([4, 5]), -1));
console.log([...Array(3).keys()].map((k) => walk(new Uint8Array([k, 2, 3]), -1)).join());
