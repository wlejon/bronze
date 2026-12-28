// Every space the language calls white space or a line terminator is trimmed
// from text read as a number, whichever conversion reads it: ToNumber,
// StringToBigInt (`==`, `<` and BigInt()), parseInt and parseFloat.
const spaces = [
    0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x20, 0xa0, 0x1680, 0x2000, 0x2003, 0x200a,
    0x2028, 0x2029, 0x202f, 0x205f, 0x3000, 0xfeff,
];
const others = [0x00, 0x85, 0x180e, 0x200b, 0x2060];

function big(text) {
    try {
        return BigInt(text).toString();
    } catch (e) {
        return e.name;
    }
}

for (const code of [...spaces, ...others]) {
    const ws = String.fromCharCode(code);
    const around = ws + "7" + ws;
    console.log(
        code.toString(16),
        Number(around),
        big(around),
        big(ws),
        7n == around,
        around == 7n,
        0n == ws,
        6n < around,
        around < 8n,
        parseInt(around),
        parseFloat(around),
        parseInt(ws + "-0x1f"),
        parseFloat(ws + "-1.5e1" + ws),
    );
}
// Inside the digits, or between a sign and them, no space is allowed.
console.log(1n == "1\u00a01", 1n == "-\u00a01", big("1\u20031"), parseInt("1\u20031"), parseFloat("-\u00a01"));
