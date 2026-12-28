// One `finally` body serves every way out of its `try`: the ways that cross
// several, that one body changes for another, and that a loop goes on after.
const out = [];
const log = (...a) => out.push(a.join(":"));
const show = (name, f) => {
    let r;
    try { r = "returns " + String(f()); } catch (e) { r = "throws " + String(e); }
    console.log(name, out.join(" "), r);
    out.length = 0;
};

// The value is taken before the body runs, whatever its type.
const early = (v) => { let x = v; try { return x; } finally { x = "changed"; log("f"); } };
for (const v of [1, 1.5, true, "s", null, undefined, 7n]) show("early " + String(v), () => early(v));

// Every way out of one `try`.
function ways(k) {
    outer: for (let i = 0; i < 3; i++) {
        for (const j of [10, 20]) {
            try {
                if (k === 0) continue;
                if (k === 1) break;
                if (k === 2) continue outer;
                if (k === 3) break outer;
                if (k === 4) return i + j;
                if (k === 5) return;
                if (k === 6) throw "t" + j;
                log("end", i, j);
            } finally {
                log("f", i, j);
            }
            log("after", i, j);
        }
        log("inner done", i);
    }
    return "end";
}
for (let k = 0; k < 8; k++) show("ways " + k, () => ways(k));

// A way out through three of them, one of which may take it over.
function through(k) {
    for (let i = 0; i < 2; i++) {
        try {
            try {
                try {
                    if (k & 1) return "first";
                    throw "first";
                } finally {
                    log("a");
                    if (k & 2) throw "second";
                }
            } finally {
                log("b");
                if (k & 4) continue;
            }
        } catch (e) {
            log("caught", e);
        } finally {
            log("c");
            if (k & 8) return "third";
        }
    }
    return "end";
}
for (let k = 0; k < 16; k++) show("through " + k, () => through(k));

// A `finally` in a `finally`, each with exits: the size of the code is that of
// the source, not of the ways through it. The loop in the body names its own
// `e`, and the one outside keeps its value.
function nested(x) {
    let n = 0;
    try {
        throw "e0";
    } catch (e) {
        try {
            if (x === 0) return e;
            if (x === 1) throw "e1";
        } finally {
            for (const i of [1, 2]) { try { if (i === x) throw i; } catch (e) { log("in", e); } finally { n++; } }
            try { if (x === 2) return n; } finally {
                try { if (x === 3) return -n; } finally {
                    try { if (x === 4) throw e + n; } finally { log("deep", e, n); }
                }
            }
        }
        log("after", e);
    }
    return "end";
}
for (let x = 0; x < 6; x++) show("nested " + x, () => nested(x));

// The iterator is closed on the way, between the two bodies.
function* it() { try { yield 1; yield 2; } finally { log("closed"); } }
function closes(k) {
    try {
        for (const v of it()) { try { if (k) return v; else break; } finally { log("f"); } }
    } finally { log("last"); }
}
show("closes 0", () => closes(0));
show("closes 1", () => closes(1));

// A `yield` in the body holds the completion that is on its way.
function* gen() { try { yield 1; } finally { yield "held"; log("resumed"); } return "end"; }
for (const how of ["next", "return", "throw"]) {
    show("gen " + how, () => {
        const g = gen();
        g.next();
        const a = g[how]("v").value;
        const b = g.next();
        return [a, b.value, b.done].join();
    });
}
