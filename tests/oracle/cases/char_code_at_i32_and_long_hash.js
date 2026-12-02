// In-bounds String.prototype.charCodeAt i32 specialization, ordered-compare
// IsI32 folding, OOB NaN preservation, and Latin-1 vs UTF-16 long-string hash
// equivalence.

function sumCounted(s) {
    let acc = 0;
    for (let i = 0; i < s.length; ++i) {
        acc += s.charCodeAt(i);
    }
    return acc;
}

function scanWithTable(s, start, table) {
    let pos = start;
    let acc = 0;
    while (pos < s.length) {
        const ch = s.charCodeAt(pos);
        if (ch < 128) {
            acc += table[ch];
        } else {
            acc += 7;
        }
        pos++;
    }
    return acc;
}

function probeOob(s, idx) {
    const ch = s.charCodeAt(idx);
    const lt = ch < 128;
    const ge = ch >= 0;
    const eqSelf = ch === ch;
    const eqZero = ch === 0;
    const i32 = ch | 0;
    return [Number.isNaN(ch), lt, ge, eqSelf, eqZero, i32].join(",");
}

function testCharCodeAt() {
    const ascii = "abcdefghijklmnopqrstuvwxyz0123456789_ABCDEFGHIJKLMNOPQRSTUVWXYZ";
    const latin1 = "caf\u00e9-na\u00efve-r\u00e9sum\u00e9-\u00ff\u0080\u0000end";
    const utf16 = "alpha\u03b1beta\u2603gamma\u4e2ddelta";
    const viewAscii = ("prefix_" + ascii + "_suffix").slice(7, 7 + ascii.length);
    const viewUtf16 = ("\u0100" + ascii).slice(1);
    const table = new Uint8Array(128);
    for (let i = 0; i < 128; ++i) table[i] = (i * 3 + 1) & 15;

    let s1 = 0, s2 = 0, s3 = 0, s4 = 0, s5 = 0, w1 = 0, w2 = 0;
    for (let iter = 0; iter < 5000; ++iter) {
        s1 = sumCounted(ascii);
        s2 = sumCounted(latin1);
        s3 = sumCounted(utf16);
        s4 = sumCounted(viewAscii);
        s5 = sumCounted(viewUtf16);
        w1 = scanWithTable(ascii, 3, table);
        w2 = scanWithTable(latin1, 0, table);
    }
    // Exercise OOB at -1 and length after warmup
    let oobNeg = "";
    let oobEnd = "";
    let inB = "";
    for (let iter = 0; iter < 5000; ++iter) {
        oobNeg = probeOob(ascii, -1);
        oobEnd = probeOob(ascii, ascii.length);
        inB = probeOob(ascii, 0);
    }
    return [s1, s2, s3, s4, s5, w1, w2, oobNeg, oobEnd, inB].join("|");
}

function testLongHashEquivalence() {
    const lens = [7, 8, 31, 32, 33, 63, 64, 65, 95, 100];
    const map = new Map();
    const obj = {};
    let hits = 0;
    for (let li = 0; li < lens.length; ++li) {
        const len = lens[li];
        let base = "";
        for (let i = 0; i < len; ++i) {
            base += String.fromCharCode(33 + ((i * 7 + li * 13) % 90));
        }
        const utf16Copy = ("\u0100" + base).slice(1);
        map.set(base, len * 10 + 1);
        obj[base] = len * 10 + 2;
        if (map.get(utf16Copy) === len * 10 + 1) hits++;
        if (obj[utf16Copy] === len * 10 + 2) hits++;
        // Also reverse direction: insert UTF-16 view, look up Latin-1
        const map2 = new Map();
        const obj2 = {};
        map2.set(utf16Copy, len * 10 + 3);
        obj2[utf16Copy] = len * 10 + 4;
        if (map2.get(base) === len * 10 + 3) hits++;
        if (obj2[base] === len * 10 + 4) hits++;
    }
    return hits + "/" + (lens.length * 4);
}

console.log("cca:", testCharCodeAt());
console.log("hash:", testLongHashEquivalence());
