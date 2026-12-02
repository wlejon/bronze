// Exact int32 Math.min / Math.max specialization & short-diamond negative array indexing

function testStrictI32MinMax() {
    let sumMin = 0;
    let sumMax = 0;
    const mn = Math.min;
    const mx = Math.max;
    for (let i = 0; i < 400; i++) {
        const a = (i * 17) - 3000;
        const b = 1000 - (i * 13);
        const cMin = Math.min(a, b);
        const cMax = Math.max(a, b);
        const clamped = Math.min(Math.max(a, -500), 500);
        const indirectMin = mn(a, b);
        const indirectMax = mx(a, b);
        sumMin += cMin + indirectMin + clamped;
        sumMax += cMax + indirectMax;
    }
    // Boundary INT32 values
    let edgeSum = 0;
    const vals = [-2147483648, -1, 0, 1, 2147483647];
    for (let i = 0; i < 300; i++) {
        const x = vals[i % vals.length] | 0;
        const y = vals[(i + 2) % vals.length] | 0;
        edgeSum += Math.min(x, y) - Math.max(x, y);
    }
    return sumMin + ":" + sumMax + ":" + edgeSum;
}

function testMixedFloatNegZeroNaN() {
    let negZeroCount = 0;
    let nanCount = 0;
    let fracSum = 0;
    for (let i = 0; i < 400; i++) {
        // Mixed phi: {0, -0.0}
        const a = (i & 1) ? -0 : 0;
        const b = (i & 2) ? 0 : -0;
        if (Object.is(Math.min(a, b), -0)) negZeroCount++;
        if (Object.is(Math.max(a, b), -0)) negZeroCount += 1000;

        // Mixed phi: {0, 1.5}
        const c = (i & 1) ? 1.5 : 0;
        const d = (i & 2) ? 0.5 : 2;
        fracSum += Math.min(c, d) + Math.max(c, d);

        // Mixed phi: {0, NaN}
        const n = (i & 3) === 0 ? NaN : i;
        if (Number.isNaN(Math.min(n, i + 1))) nanCount++;
        if (Number.isNaN(Math.max(i + 1, n))) nanCount += 1000;
    }
    return negZeroCount + ":" + fracSum + ":" + nanCount;
}

function testNegIndexHelper() {
    function at(arr, t) {
        return arr[t < 0 ? arr.length + t : t];
    }
    const a = [10, 20, 30, 40, 50];
    let total = 0;
    let undefs = 0;
    for (let i = 0; i < 400; i++) {
        const idx = (i % 7) - 3; // -3..3
        const v = at(a, idx);
        if (v === undefined) undefs++;
        else total += v;
    }
    // Out-of-bounds negative & positive, plus float fallback
    const oobNeg = at(a, -6);
    const oobPos = at(a, 5);
    const flt = at(a, 1.5);
    return total + ":" + undefs + ":" + String(oobNeg) + ":" + String(oobPos) + ":" + String(flt);
}

console.log("i32:", testStrictI32MinMax());
console.log("mixed:", testMixedFloatNegZeroNaN());
console.log("at:", testNegIndexHelper());
