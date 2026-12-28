// 7.1.1 ToPrimitive, step by step: what is read of the object, in which order,
// what is called with which receiver and arguments, and what a throw at each
// step leaves undone.
let log = [];
const show = (v) =>
    typeof v === "symbol" ? v.toString() : typeof v === "bigint" ? v + "n" : typeof v === "string" ? JSON.stringify(v)
        : typeof v === "object" && v !== null ? "object" : typeof v === "function" ? "function" : Object.is(v, -0) ? "-0" : String(v);

// A method of each sort: what is not callable, and callables that answer a
// primitive, an object, or throw.
const answering = (name, answer) => function (...args) {
    log.push(name + "(" + args.map(show).join() + ")" + (this === subject ? "" : " other this"));
    if (answer === "throws") throw new RangeError(name);
    return answer;
};
const sorts = (name) => [
    ["absent"],
    ["undefined", undefined],
    ["null", null],
    ["number", 1],
    ["object", {}],
    ["primitive", answering(name, 7)],
    ["text", answering(name, "t")],
    ["nothing", answering(name, undefined)],
    ["gives object", answering(name, {})],
    ["gives function", answering(name, () => 1)],
    ["throws", answering(name, "throws")],
    ["arrow", (...args) => { log.push(name + "=>" + args.map(show).join()); return 8n; }],
    ["bound", answering(name, 9).bind(null, "b")],
    ["proxy", new Proxy(answering(name, 10), {})],
    ["class", class { constructor() {} }],
];
let subject;
function make(parts) {
    const holder = Object.create(null);
    for (const [key, [sort, value]] of parts) {
        if (sort === "absent") continue;
        Object.defineProperty(holder, key, {
            get() {
                log.push("get " + String(key.description || key) + (this === subject ? "" : " other this"));
                if (sort === "get throws") throw new EvalError("get");
                return value;
            },
        });
    }
    return holder;
}
const uses = {
    "default": (o) => o + "", "number": (o) => +o, "string": (o) => `${o}`, "key": (o) => ({ 7: "seven", t: "tee" })[o],
    "==": (o) => o == 7, "<": (o) => o < 8, "-": (o) => o - 1, "BigInt": (o) => BigInt(o), "String": (o) => String(o),
    "Date": (o) => new Date(o).getTime(),
};
function tell(what, parts, names) {
    for (const name of names) {
        log = [];
        subject = make(parts);
        let answer;
        try {
            answer = show(uses[name](subject));
        } catch (e) {
            answer = e.name;
        }
        console.log(what, "|", name, "|", log.join(" "), "|", answer);
    }
}
const all = Object.keys(uses);
const getThrows = ["get throws"];
for (const exotic of [...sorts("exotic"), getThrows]) {
    tell("exotic " + exotic[0], [[Symbol.toPrimitive, exotic], ["valueOf", ["", answering("valueOf", 1)]]], all);
}
for (const v of [...sorts("valueOf"), getThrows]) {
    for (const t of [...sorts("toString"), getThrows]) {
        tell(v[0] + ", " + t[0], [["valueOf", v], ["toString", t]], ["default", "number", "string"]);
    }
}

// Each operator, where the left operand's conversion throws: the right one's
// does not run. And where the right one's does.
const operators = {
    "+": (a, b) => a + b, "-": (a, b) => a - b, "**": (a, b) => a ** b, "&": (a, b) => a & b, ">>>": (a, b) => a >>> b,
    "<": (a, b) => a < b, ">": (a, b) => a > b, "<=": (a, b) => a <= b, ">=": (a, b) => a >= b, "==": (a, b) => a == b,
    "chain": (a, b) => "<" + a + b + ">", "template": (a, b) => `${a}${b}`,
};
const left = { valueOf() { log.push("left"); return 1; }, toString() { log.push("left text"); return "l"; } };
const right = { valueOf() { log.push("right"); return 2; }, toString() { log.push("right text"); return "r"; } };
const bad = (name) => ({ [Symbol.toPrimitive](hint) { log.push(name + ":" + hint); throw new RangeError(name); } });
for (const name in operators) {
    for (const [a, b] of [[bad("bad left"), right], [left, bad("bad right")], [bad("bad left"), bad("bad right")], [Symbol("s"), bad("bad right")], [bad("bad left"), 1n]]) {
        log = [];
        let answer;
        try {
            answer = show(operators[name](a, b));
        } catch (e) {
            answer = e.name + (e instanceof RangeError ? " " + e.message : "");
        }
        console.log(name, "|", log.join(" "), "|", answer);
    }
}
let kept = bad("kept");
const before = kept;
for (const step of [() => kept++, () => --kept, () => (kept += 1), () => (kept = -kept)]) {
    try { step(); } catch (e) { console.log(e.message, kept === before); }
}

// Built-in objects, and a Proxy, whose traps see the reads.
const seen = new Proxy({ valueOf: () => 5 }, { get(t, k) { log.push("get " + String(k)); return t[k]; } });
log = [];
console.log(seen + 1, `${seen < 6}`, log.join(" "));
for (const o of [[], [1, [2, 3]], {}, () => 1, new Date(NaN), /a/g, new Map(), Object(1n), Object("s"), Object(true), new Error("e"), Math, JSON]) {
    console.log(show(o + ""), Number.isNaN(Number(o instanceof BigInt ? 0 : o)), show(`${o}`));
}
for (const hint of ["default", "string", "number", "other", undefined]) {
    try {
        const d = Object.create(Date.prototype, { valueOf: { value: () => 1 }, toString: { value: () => "d" } });
        console.log(show(Date.prototype[Symbol.toPrimitive].call(d, hint)));
    } catch (e) {
        console.log(e.name);
    }
}
