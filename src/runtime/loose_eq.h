#pragma once

namespace bronze::runtime {

// ECMA-262 IsLooselyEqual, as a template over the world it runs in, so one
// source is both what `==` runs (rt_operator.cpp, over Value and Rooted) and
// what is proven equal to the standard's steps (check/prove_operators.h, over
// symbolic values, every path of it).
//
// A World has a Slot (a rooted operand: get and set) and
//     toNumber(v)               7.1.4 of a primitive, comparable with ==
//     number(d)                 the value of a double
//     sameText(a, b)            two Strings, by code unit
//     sameBigInt(a, b)          two BigInts of one mathematical value
//     textToBigInt(v, out)      7.1.14 StringToBigInt into an Integer; false
//                               for a string that is not an integer literal
//     bigIntIsInteger(v, i), bigIntIsNumber(v, n)
//                               a BigInt against an Integer, or a Number, by
//                               mathematical value
//     sameBits(a, b)
//     toPrimitive(slot)         7.1.1 with no hint; may run user code
//     noProgress()              does not return
//
// The order is the specification: `null == 0` is false only because the
// nullish rows answer before any ToNumber can run, and reordering the
// coercions would make it true.
//
// The RESTART the spec writes as recursion is a loop over two roots here, and
// that is not a stylistic choice. A conversion can be a user `valueOf` and so
// can collect, which would leave the operand it did NOT convert stale in any
// recursion that passed raw bits. Two rooted slots, rewritten in place, is the
// shape that survives. Each pass strictly reduces what is left to convert (an
// object becomes a primitive, a boolean becomes a number), so the bound below
// is a tripwire for a step that failed to make progress, not a real limit.
template <class World>
bool looselyEqual(World& w, typename World::Slot& aRoot, typename World::Slot& bRoot) {
    for (int pass = 0; pass < 8; ++pass) {
        const auto a = aRoot.get();
        const auto b = bRoot.get();

        const bool aNullish = a.isNull() || a.isUndefined() || a.isHole();
        const bool bNullish = b.isNull() || b.isUndefined() || b.isHole();
        // null and undefined are loosely equal to each other and to NOTHING
        // else: not to 0, not to false, not to "". This is checked before any
        // conversion, which is exactly what makes that true.
        if (aNullish || bNullish) return aNullish && bNullish;

        const bool aNum = a.isNumber();
        const bool bNum = b.isNumber();

        // Same type: strict equality, NaN and signed zero included. A BigInt
        // is not the same type as a Number; the two compare by mathematical
        // value, in an arm of their own below.
        if (aNum && bNum) return w.toNumber(a) == w.toNumber(b);
        if (a.isString() && b.isString()) return w.sameText(a, b);
        if (a.isBool() && b.isBool()) return a.asBool() == b.asBool();
        if (a.isObject() && b.isObject()) return w.sameBits(a, b);
        // A value compare, not the pointer compare `sameBits` would be.
        if (a.isBigInt() && b.isBigInt()) return w.sameBigInt(a, b);
        // A BigInt against a String parses the string with StringToBigInt, and
        // a string that is not one makes the answer FALSE rather than an
        // error. `0n == ""` is true, because the empty string is 0n.
        if ((a.isBigInt() && b.isString()) || (a.isString() && b.isBigInt())) {
            const bool leftIsBig = a.isBigInt();
            typename World::Integer parsed;
            if (!w.textToBigInt(leftIsBig ? b : a, parsed)) return false;
            return w.bigIntIsInteger(leftIsBig ? a : b, parsed);
        }

        // A symbol is loosely equal to the same symbol and to nothing else.
        // The standard reaches that by omission (no step converts a Symbol),
        // so the answer for every mixed pairing is false WITHOUT a conversion,
        // which keeps `sym == "Symbol(tag)"` false rather than a TypeError. An
        // object on the other side is the one exception: Symbol is among the
        // types whose object counterpart is ToPrimitive'd, so
        // `sym == { [Symbol.toPrimitive]: () => sym }` is true.
        if ((a.isSymbol() || b.isSymbol()) && !a.isObject() && !b.isObject()) {
            return w.sameBits(a, b);
        }

        // A boolean operand is ToNumber'd and the comparison restarts, so
        // `true == "1"` becomes `1 == "1"` becomes `1 == 1`.
        if (a.isBool()) {
            aRoot.set(w.number(a.asBool() ? 1.0 : 0.0));
            continue;
        }
        if (b.isBool()) {
            bRoot.set(w.number(b.asBool() ? 1.0 : 0.0));
            continue;
        }

        // Number against string: the STRING is converted, never the number, so
        // `2 == "2.0"` is true and `1 == "1x"` is false.
        if (aNum && b.isString()) return w.toNumber(a) == w.toNumber(b);
        if (a.isString() && bNum) return w.toNumber(a) == w.toNumber(b);

        // A BigInt against a Number, compared as MATHEMATICAL values with no
        // conversion in either direction. A non-finite Number is never equal
        // to any BigInt, which the exact comparison already answers.
        if (a.isBigInt() && bNum) return w.bigIntIsNumber(a, w.toNumber(b));
        if (aNum && b.isBigInt()) return w.bigIntIsNumber(b, w.toNumber(a));

        // An object against a primitive is ToPrimitive'd with NO hint and the
        // comparison restarts. Hint default is what makes `[1] == 1` true
        // (`valueOf` is asked first, answers the array itself, and `toString`
        // then gives "1"), and it is also what makes `new String("ab") == "ab"`
        // true where `===` is false, which is the whole observable difference
        // between a wrapper and what it wraps.
        if (b.isObject()) {
            w.toPrimitive(bRoot);
            continue;
        }
        if (a.isObject()) {
            w.toPrimitive(aRoot);
            continue;
        }
        // Two primitives of types no step above paired up.
        return false;
    }
    w.noProgress();
}

}  // namespace bronze::runtime
