const inputs = [
    0, -0, 1, -1, 42.5, -123.75, 2147483647, -2147483648,
    Infinity, -Infinity, NaN,
    undefined, null, true, false,
    "", "0", "42", "NaN", "Infinity",
    {}, [], () => 1, Symbol("s"), 10n,
];

function runDirect() {
    let out = "";
    for (let i = 0; i < inputs.length; ++i) {
        const v = inputs[i];
        out += (Number.isFinite(v) ? "1" : "0") + (Number.isNaN(v) ? "1" : "0");
    }
    return out;
}

const fnFinite = Number.isFinite;
const fnNaN = Number.isNaN;
function runAliased() {
    let out = "";
    for (let i = 0; i < inputs.length; ++i) {
        const v = inputs[i];
        out += (fnFinite(v) ? "1" : "0") + (fnNaN(v) ? "1" : "0");
    }
    return out;
}

function mixedField(o) {
    return Number.isFinite(o.x) && !Number.isNaN(o.x);
}

let a = "", b = "";
for (let r = 0; r < 1200; ++r) {
    a = runDirect();
    b = runAliased();
}
let okCount = 0;
const objs = [{ x: 1.5 }, { x: undefined }, { x: NaN }, { x: Infinity }, { x: "3" }, { x: -4 }];
for (let r = 0; r < 1500; ++r) {
    if (mixedField(objs[r % objs.length])) ++okCount;
}
console.log(a);
console.log("match", a === b, "mixed", okCount);
