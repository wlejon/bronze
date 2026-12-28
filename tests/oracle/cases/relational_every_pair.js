// `<`, `>`, `<=` and `>=` over every pair of a set of values with something of
// each type, objects among them. A pair is one hex digit: 1 for `<`, 2 for `>`,
// 4 for `<=`, 8 for `>=`; `!` where all four raise a TypeError.
let log = "";
const say = (name, answer) => ({
    [Symbol.toPrimitive](hint) {
        log += " " + name + ":" + hint;
        return answer;
    },
});
const values = [
    undefined, null, true, false, 0, -0, 1, 2.5, -1, NaN, Infinity, -Infinity, 9007199254740992,
    "", "1", "10", "2", "a", "ab", "\u00e9", "\u4e00", "0x10", "1.5",
    0n, 1n, -1n, 9007199254740993n, 18446744073709551616n, -18446744073709551616n,
    Symbol("s"),
    say("one", 1), say("text", "2"), say("big", 3n), say("nan", NaN), say("symbol", Symbol("t")),
    { valueOf() { log += " valueOf"; return 5; }, toString() { log += " toString"; return "x"; } },
    [7],
];
const operators = [(a, b) => a < b, (a, b) => a > b, (a, b) => a <= b, (a, b) => a >= b];
function digit(a, b) {
    let bits = 0;
    let raised = 0;
    operators.forEach((op, i) => {
        try {
            if (op(a, b)) bits |= 1 << i;
        } catch (e) {
            raised += e instanceof TypeError ? 1 : 100;
        }
    });
    return raised === 0 ? bits.toString(16) : raised === 4 ? "!" : "?";
}
for (const a of values) console.log(values.map((b) => digit(a, b)).join(""));

// Which operand is converted when, and with which hint: the left one first,
// whichever operand IsLessThan is asked about first.
const objects = values.slice(-7, -1);
for (const a of objects) {
    for (const b of [1, "2", 3n, Symbol.iterator, undefined, objects[0], objects[4], objects[5]]) {
        const calls = operators.map((op) => {
            log = "";
            try {
                op(a, b);
            } catch (e) {
                log += " " + e.name;
            }
            return log;
        });
        console.log(calls.every((c) => c === calls[0]) ? calls[0].trim() : calls.join(" /"));
    }
}
