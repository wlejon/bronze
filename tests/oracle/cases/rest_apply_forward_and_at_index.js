// Non-escaping ArrayLiteral -> ApplyArgs forwarding for rest-parameter wrappers
// and scoped short-diamond ternary-index i32 specialization (`this[t < 0 ? this.length + t : t]`).

const wrap = (name, getFn) => (flags, recv, ...rest) =>
    (flags | 1) && recv == null ? undefined : (getFn.call(recv) ?? recv[name]).apply(recv, rest);

function myAt(t) {
    return this[t < 0 ? this.length + t : t];
}

const callAt = wrap("at", function() {
    if (Array.isArray(this) || typeof this === "string") return myAt;
});

const callSlice = wrap("slice", function() {
    if (Array.isArray(this)) return Array.prototype.slice;
});

function testRestApplyAndAt() {
    const arr = [10, 20, 30, 40, 50];
    const str = "abcdef";
    let sum = 0;
    let charCodes = 0;
    let sliceSum = 0;
    let nullCount = 0;
    let zeroArgSum = 0;
    for (let i = 0; i < 5000; ++i) {
        const idx = (i & 1) ? -1 : (i % 5);
        sum += callAt(0, arr, idx);
        charCodes += callAt(0, str, (i & 1) ? -2 : (i % 6)).charCodeAt(0);
        if (callAt(1, null, -1) === undefined) nullCount++;
        zeroArgSum += callAt(0, arr) === 10 ? 1 : 0; // undefined -> 0 in this[undefined]? No, myAt(undefined) -> undefined!
        const sl = callSlice(0, arr, 1, 4);
        sliceSum += sl[0] + sl[1] + sl[2];
    }

    // Custom non-function receiver with own `.apply(self, args)` after warmup:
    // verifies lower_apply_args_inline helper materializes fresh Array via bronze_rest_args.
    const customRecv = {
        x: "ok",
        at: {
            apply(self, args) {
                return self.x + ":" + Array.isArray(args) + ":" + args.length + ":" + args[0] + ":" + args[1];
            }
        }
    };
    const customOut = callAt(0, customRecv, -7, 99);

    // Cold guard deopt between rest ArrayLiteral creation and .apply:
    // novel receiver shape forces inlined getFn guard to exit and reconstruct rest array.
    const novel = { at(a, b) { return a * 10 + b; } };
    const deoptOut = callAt(0, novel, 4, 2);

    // myAt edge cases after warmup
    const edgeFloat = myAt.call(arr, 1.5);
    const edgeNegOob = myAt.call(arr, -99);
    const edgePosOob = myAt.call(arr, 5);
    const edgeNegZero = myAt.call(arr, -0);
    const edgeNaN = myAt.call(arr, NaN);

    return [
        sum, charCodes, sliceSum, nullCount, zeroArgSum,
        customOut, deoptOut,
        String(edgeFloat), String(edgeNegOob), String(edgePosOob), edgeNegZero, String(edgeNaN)
    ].join("|");
}

function testOwnAndProtoApplyOverride() {
    const fn = (a, b) => a + b;
    const fwd = (...args) => fn.apply(null, args);
    let pre = 0;
    for (let i = 0; i < 3000; ++i) pre += fwd(i & 7, 3);
    const origApply = Function.prototype.apply;
    fn.apply = function(t, arr) {
        return origApply.call(this, t, arr) + 1000;
    };
    const mutated = fwd(5, 6);
    delete fn.apply;
    const restored = fwd(5, 6);
    Object.setPrototypeOf(fn, {
        apply(t, arr) {
            return origApply.call(this, t, arr) + 2000;
        }
    });
    const customProto = fwd(5, 6);
    Object.setPrototypeOf(fn, Function.prototype);
    return pre + ":" + mutated + ":" + restored + ":" + customProto;
}

console.log("main:", testRestApplyAndAt());
console.log("override:", testOwnAndProtoApplyOverride());
