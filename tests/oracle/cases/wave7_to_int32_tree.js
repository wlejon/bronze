const u32 = new Uint32Array([0xffffffff, 0x80000000, 0x7fffffff, 0x12345678, 0, 1, 0x428a2f98, 0x71374491]);
const i32 = new Int32Array([-1, -2147483648, 2147483647, 0x12345678]);

function rotr(x, k) { return (x >>> k) | (x << (32 - k)); }

function shaStep(a, b, c, d, arr, idx) {
    const s0 = rotr(a, 2) ^ rotr(a, 13) ^ (a >>> 22);
    const s1 = rotr(b, 6) ^ rotr(b, 11) ^ (b >>> 25);
    const t = s0 + s1 + arr[idx] + arr[(idx + 1) & 7] + 0x428a2f98 | 0;
    const u = (a >>> 0) + (b >>> 0) + (c >>> 0) - d - 0xffffffff | 0;
    return [t, u];
}

function nonExact(x) {
    return (x + 0.5) | 0;
}

let out = [];
for (let r = 0; r < 1000; ++r) {
    const [t, u] = shaStep(i32[r & 3], i32[(r + 1) & 3], u32[(r + 2) & 7], u32[(r + 3) & 7], u32, r & 7);
    if (r >= 992) out.push(t + ":" + u);
}
console.log("sha", out.join(","));
console.log("frac", nonExact(1.25), nonExact(-2.75), nonExact(0xffffffff));
