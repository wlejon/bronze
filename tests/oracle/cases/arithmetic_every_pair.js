// The arithmetic operators over every pair of a set of values with something of
// each type, objects among them, and chains of `+`, which are compiled as one.
let log = "";
const say = (name, answer) => ({
    [Symbol.toPrimitive](hint) {
        log += " " + name + ":" + hint;
        return answer;
    },
});
const values = [
    undefined, null, true, false, 0, -0, 1, 2.5, -7, NaN, Infinity, -Infinity, 4294967297, 1e300,
    "", "3", "ab", "\u4e00", "0x10",
    0n, 3n, -2n, 18446744073709551617n,
    Symbol("s"),
    say("one", 1), say("text", "2"), say("big", 3n), say("symbol", Symbol("t")),
    { valueOf() { log += " valueOf"; return 5; }, toString() { log += " toString"; return "x"; } },
    [7],
];
const operators = {
    "+": (a, b) => a + b, "-": (a, b) => a - b, "*": (a, b) => a * b, "/": (a, b) => a / b,
    "%": (a, b) => a % b, "&": (a, b) => a & b, "|": (a, b) => a | b, "^": (a, b) => a ^ b,
    "<<": (a, b) => a << b, ">>": (a, b) => a >> b, ">>>": (a, b) => a >>> b,
};
const show = (v) =>
    typeof v === "string" ? JSON.stringify(v) : typeof v === "bigint" ? v + "n" : Object.is(v, -0) ? "-0" : String(v);
function run(f, ...args) {
    log = "";
    try {
        return show(f(...args));
    } catch (e) {
        return e.name === "TypeError" ? "!" : e.name;
    }
}
for (const name in operators) {
    console.log(name);
    for (const a of values) console.log(values.map((b) => run(operators[name], a, b)).join(" "));
}

// `**` where its answer is exact.
const powers = [undefined, null, true, 0, -0, 1, 2, -2, 0.5, NaN, Infinity, -Infinity, "3", 0n, 2n, -1n, Symbol("s"), say("big", 3n)];
console.log("**");
for (const a of powers) console.log(powers.map((b) => run((x, y) => x ** y, a, b)).join(" "));

const unary = {
    "-": (a) => -a, "~": (a) => ~a, "++a": (a) => ++a, "--a": (a) => --a,
    "a++": (a) => { const old = a++; return show(old) + " then " + show(a); },
    "a--": (a) => { const old = a--; return show(old) + " then " + show(a); },
};
for (const name in unary) console.log(name, values.map((a) => run(unary[name], a)).join(" "));

// Which operand is converted when, and with which hint.
const objects = values.slice(-6, -1);
for (const name of ["+", "-", "<<"]) {
    for (const a of objects) {
        for (const b of [1, "2", 3n, Symbol.iterator, objects[0], objects[3], objects[4]]) {
            const forward = run(operators[name], a, b) + log;
            console.log(name, forward, "|", run(operators[name], b, a) + log);
        }
    }
}

// Chains: from the left, each operand converted at its own `+`.
const chains = [
    (a, b, c) => a + b + c,
    (a, b, c) => a + (b + c),
    (a, b, c) => "<" + a + b + c + ">",
    (a, b, c) => a + b + "," + c,
    (a, b, c) => a + "" + b + (c + a),
    (a, b, c) => "<" + (a - b) + c,
    (a, b, c) => `${a}${b}` + c,
];
const links = [undefined, 1, "s", 3n, objects[1], objects[4]];
chains.forEach((chain, i) => {
    console.log("chain", i);
    for (const a of links) {
        for (const b of links) console.log(links.map((c) => run(chain, a, b, c) + log).join("; "));
    }
});
function append(...parts) {
    let text = "";
    for (const p of parts) text += p;
    return text;
}
for (const a of links) console.log(run(append, 1, a, 2) + log);
