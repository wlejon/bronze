#pragma once

namespace bronze::runtime {

// ECMA-262 13.10's `<`, `>`, `<=` and `>=` over IsLessThan, as templates over
// the world they run in, so one source is both what the operators run
// (rt_operator.cpp, over Value and Rooted) and what is proven equal to the
// standard's steps (check/prove_operators.h, over symbolic values).
//
// A World has Value, a Slot (a rooted operand: made from a Value, and get),
// Number, Integer and
//     toNumber(v)               7.1.4 of a primitive; raises for a Symbol
//     numberOf(v)               the Number that v is
//     constant(d), nan(), isNaN(n)
//                               and a Number compares with < and <=
//     textLess(a, b)            two Strings, by code unit
//     textToBigInt(v, out)      7.1.14 StringToBigInt into an Integer; false
//                               for a string that is not an integer literal
//     bigIntLess(a, b), bigIntLessInteger(v, i), integerLessBigInt(i, v),
//     bigIntLessNumber(v, n), numberLessBigInt(n, v)
//                               by mathematical value; n may be infinite and is
//                               no NaN
//     toPrimitiveNumber(slot)   7.1.1 with hint number, of an object; may run
//                               user code

enum class RelOp { Less, Greater, LessEqual, GreaterEqual };

// IsLessThan's result is a Boolean **or undefined**. The third answer is the
// whole reason the four operators are not one compare and its negation: 13.10
// maps undefined to false for every one of them, while `!` maps it to true for
// two of them.
enum class LessThan { False, True, Undefined };

// `x < y` in the spec's own terms.
//
// `leftFirst` is the standard's own flag, and it is observable because step 1
// runs user code: `a > b` converts `a` before `b` even though it asks
// IsLessThan(b, a), so the order of the two `valueOf` calls follows the SOURCE
// and not the argument list. Both operands are rooted before either conversion
// runs, because the second call can collect and move what the first returned.
template <class World>
LessThan isLessThan(World& w, typename World::Slot& x, typename World::Slot& y, bool leftFirst) {
    const auto answer = [](bool less) { return less ? LessThan::True : LessThan::False; };
    const auto convert = [&](typename World::Slot& operand) {
        if (operand.get().isObject()) w.toPrimitiveNumber(operand);
    };
    convert(leftFirst ? x : y);
    convert(leftFirst ? y : x);
    // Both are primitive now, and nothing below allocates.
    const typename World::Value px = x.get();
    const typename World::Value py = y.get();

    // Step 3: both Strings, compared by code unit with NOTHING converted. It
    // comes before ToNumeric, which is why `"2" < "10"` is false where
    // `2 < 10` is true: the digits are never read as digits.
    if (px.isString() && py.isString()) return answer(w.textLess(px, py));
    // Steps 4.a and 4.b: a BigInt against a STRING parses the string with
    // StringToBigInt rather than with ToNumber, and a string that is not a
    // StringIntegerLiteral makes the whole comparison *undefined*, so
    // `1n < "2"` is true and `1n < "2x"` is false for every one of the four
    // operators.
    if (px.isBigInt() && py.isString()) {
        typename World::Integer ny;
        if (!w.textToBigInt(py, ny)) return LessThan::Undefined;
        return answer(w.bigIntLessInteger(px, ny));
    }
    if (px.isString() && py.isBigInt()) {
        typename World::Integer nx;
        if (!w.textToBigInt(px, nx)) return LessThan::Undefined;
        return answer(w.integerLessBigInt(nx, py));
    }
    if (px.isBigInt() && py.isBigInt()) return answer(w.bigIntLess(px, py));
    // A BigInt against a Number compares MATHEMATICAL values, the one place
    // the two numeric types meet without an error: `9007199254740993n >
    // 9007199254740992` is true, which converting either side to the other's
    // type could not give.
    if (px.isBigInt()) {
        const typename World::Number ny = w.toNumber(py);
        if (w.isNaN(ny)) return LessThan::Undefined;
        return answer(w.bigIntLessNumber(px, ny));
    }
    if (py.isBigInt()) {
        const typename World::Number nx = w.toNumber(px);
        if (w.isNaN(nx)) return LessThan::Undefined;
        return answer(w.numberLessBigInt(nx, py));
    }
    // Two Numbers; undefined for a NaN on either side, which includes a string
    // that does not parse as a number. A Symbol raises.
    const typename World::Number nx = w.toNumber(px);
    const typename World::Number ny = w.toNumber(py);
    if (w.isNaN(nx) || w.isNaN(ny)) return LessThan::Undefined;
    return answer(nx < ny);
}

// The operands IsLessThan converts to Numbers with no user code and nothing
// allocated: a Number, undefined (NaN), null (+0) and a Boolean. A pair of them
// is compared here, without the roots and the conversions the general path
// opens; three.js compares an undefined field with 0 on every draw.
template <class World>
inline bool plainRelNumber(World& w, typename World::Value v, typename World::Number& out) {
    if (v.isNumber()) {
        out = w.numberOf(v);
        return true;
    }
    if (v.isUndefined()) {
        out = w.nan();
        return true;
    }
    if (v.isNull()) {
        out = w.constant(0.0);
        return true;
    }
    if (v.isBool()) {
        out = w.constant(v.asBool() ? 1.0 : 0.0);
        return true;
    }
    return false;
}

// One IsLessThan, with the operands in the order the operator's clause gives,
// and its undefined folded to false.
//
// The pairing is what matters. `a < b` and `a >= b` ask IsLessThan(a, b);
// `a > b` and `a <= b` ask IsLessThan(b, a), with LeftFirst false, so the
// conversions still run on `a` first. Within a pair the two operators differ
// only in which of the three answers they call true, and `<=` and `>=` call
// true exactly False, so the undefined a NaN produces lands on false where a
// negation of the boolean would have put it on true. A comparison of doubles
// is false for a NaN whichever it is, which is the same answer.
template <RelOp Op>
constexpr bool kRelSwapped = Op == RelOp::Greater || Op == RelOp::LessEqual;
template <RelOp Op>
constexpr LessThan kRelTrue = Op == RelOp::Less || Op == RelOp::Greater ? LessThan::True : LessThan::False;

// The operands that need roots, in a function of their own: what holds a root
// is not inlined, and `relational` is to be.
template <RelOp Op, class World>
bool relationalRooted(World& w, typename World::Value a, typename World::Value b) {
    typename World::Slot x{a};
    typename World::Slot y{b};
    return (kRelSwapped<Op> ? isLessThan(w, y, x, false) : isLessThan(w, x, y, true)) == kRelTrue<Op>;
}

template <RelOp Op, class World>
inline bool relational(World& w, typename World::Value a, typename World::Value b) {
    typename World::Number na;
    typename World::Number nb;
    if (plainRelNumber(w, a, na) && plainRelNumber(w, b, nb)) {
        if constexpr (Op == RelOp::Less) return na < nb;
        if constexpr (Op == RelOp::Greater) return nb < na;
        if constexpr (Op == RelOp::LessEqual) return na <= nb;
        if constexpr (Op == RelOp::GreaterEqual) return nb <= na;
    }
    if (a.isBigInt() && b.isBigInt()) {
        const bool less = kRelSwapped<Op> ? w.bigIntLess(b, a) : w.bigIntLess(a, b);
        return less == (kRelTrue<Op> == LessThan::True);
    }
    return relationalRooted<Op>(w, a, b);
}

}  // namespace bronze::runtime
