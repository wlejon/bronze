#pragma once

#if defined(_MSC_VER)
#define BRONZE_ALWAYS_INLINE __forceinline
#else
#define BRONZE_ALWAYS_INLINE inline __attribute__((always_inline))
#endif

namespace bronze::runtime {

// ECMA-262 13.15.3 ApplyStringOrNumericBinaryOperator, unary `-` and `~`, and
// what `++` and `--` add, as templates over the world they run in, so one
// source is both what the operators run (rt_numeric.cpp, rt_convert.cpp and
// rt_concat.cpp, over arithmetic_world.h) and what is proven equal to the
// standard's steps (check/prove_operators.h, over symbolic values).
//
// A World has Value, a Slot (a rooted operand: made from a Value, and get),
// Number and
//     numberOf(v)               the Number that v is
//     toNumber(v)               7.1.4 of a primitive; raises for a Symbol
//     box(n)                    a Number as a Value
//     numberBinary<Op>(n, m)    6.1.6.1's operation of the operator
//     negated(n), complement(n), stepped(n, up)
//     bigIntBinary<Op>(a, b), bigIntNegated(a), bigIntComplement(a),
//     bigIntStepped(a, up)      6.1.6.2's; may raise, and allocate
//     concat(a, b)              the String of two primitives' texts, one after
//                               the other; raises for a Symbol, may allocate
//     refuseSymbol(), refuseMixed<Op>(a, b)
//                               raise a TypeError
//     toPrimitive(slot), toPrimitiveNumber(slot)
//                               7.1.1 with no hint and with hint number, of an
//                               object; may run user code

enum class ArithOp { Add, Sub, Mul, Div, Mod, Pow, BitAnd, BitOr, BitXor, Shl, Shr, UShr };

// 7.1.3 ToNumeric: ToPrimitive with hint NUMBER, and then a BigInt is left
// alone where everything else becomes a Number. What is one already is the
// answer, with no root and no conversion.
template <class World>
typename World::Value toNumeric(World& w, typename World::Value v) {
    if (v.isNumber() || v.isBigInt()) return v;
    typename World::Slot slot{v};
    if (v.isObject()) w.toPrimitiveNumber(slot);
    const typename World::Value primitive = slot.get();
    if (primitive.isNumber() || primitive.isBigInt()) return primitive;
    return w.box(w.toNumber(primitive));
}

// Steps 4 to 7: two answers of ToNumeric, which must be of ONE type.
template <ArithOp Op, class World>
typename World::Value applyNumeric(World& w, typename World::Value l, typename World::Value r) {
    if (l.isBigInt() || r.isBigInt()) {
        if (l.isBigInt() && r.isBigInt()) return w.template bigIntBinary<Op>(l, r);
        w.template refuseMixed<Op>(l, r);
    }
    return w.box(w.template numberBinary<Op>(w.numberOf(l), w.numberOf(r)));
}

template <ArithOp Op, class World>
typename World::Value arithmeticRooted(World& w, typename World::Value a, typename World::Value b) {
    // The left operand all the way to a Number or a BigInt, then the right:
    // `sym - o` raises before o's `valueOf` is called. Each is rooted while the
    // other's conversion runs.
    typename World::Slot y{b};
    typename World::Slot l{toNumeric(w, a)};
    const typename World::Value r = toNumeric(w, y.get());
    return applyNumeric<Op>(w, l.get(), r);
}

// Every operator but `+`.
template <ArithOp Op, class World>
inline typename World::Value arithmetic(World& w, typename World::Value a, typename World::Value b) {
    static_assert(Op != ArithOp::Add, "`+` is `add`");
    if (a.isBigInt() && b.isBigInt()) return w.template bigIntBinary<Op>(a, b);
    if (a.isNumber() && b.isNumber()) return w.box(w.template numberBinary<Op>(w.numberOf(a), w.numberOf(b)));
    return arithmeticRooted<Op>(w, a, b);
}

// `+` in the order the standard states it, which is the whole subject of the
// function. ToPrimitive runs on BOTH operands FIRST, with no hint, and only
// then is the String test made. Testing the raw operands would put the decision
// before the conversion, and for an object that is the difference between
// `'' + {}` being "[object Object]" and being a number.
//
// No hint is not the same as hint string. `{ toString: () => 'T', valueOf: ()
// => 7 }` is 7 here and "T" under `String(...)`, because default order asks
// `valueOf` first, so `'' + o` and `String(o)` really do disagree.
template <class World>
typename World::Value addRooted(World& w, typename World::Value a, typename World::Value b) {
    typename World::Slot x{a};
    typename World::Slot y{b};
    if (a.isObject()) w.toPrimitive(x);
    if (b.isObject()) w.toPrimitive(y);
    // Both are primitive now, and nothing below holds one across an allocation.
    const typename World::Value l = x.get();
    const typename World::Value r = y.get();
    if (l.isString() || r.isString()) return w.concat(l, r);
    // Raised HERE rather than left to toNumber so that a Symbol beside a BigInt
    // is refused as a Symbol, and not for mixing.
    if (l.isSymbol() || r.isSymbol()) w.refuseSymbol();
    if (l.isBigInt() || r.isBigInt()) return applyNumeric<ArithOp::Add>(w, l, r);
    return w.box(w.template numberBinary<ArithOp::Add>(w.toNumber(l), w.toNumber(r)));
}

// The pairs that need no root, into each helper's own body: a chain of them
// makes a call for every `+` as it is.
template <class World>
BRONZE_ALWAYS_INLINE typename World::Value add(World& w, typename World::Value a, typename World::Value b) {
    if (a.isNumber() && b.isNumber()) {
        return w.box(w.template numberBinary<ArithOp::Add>(w.numberOf(a), w.numberOf(b)));
    }
    if (a.isString() && b.isString()) return w.concat(a, b);
    if ((a.isString() && b.isNumber()) || (a.isNumber() && b.isString())) return w.concat(a, b);
    if (a.isBigInt() && b.isBigInt()) return w.template bigIntBinary<ArithOp::Add>(a, b);
    return addRooted(w, a, b);
}

// 13.5.5 unary `-`. NOT `0 - x`: IEEE-754 makes 0 - 0 positive zero, and the
// sign of zero is observable.
template <class World>
typename World::Value negate(World& w, typename World::Value v) {
    const typename World::Value n = toNumeric(w, v);
    if (n.isBigInt()) return w.bigIntNegated(n);
    return w.box(w.negated(w.numberOf(n)));
}

// 13.5.6 unary `~`. Its own operation rather than `x ^ -1` because that
// spelling is a MIXING error the moment `x` is a BigInt.
template <class World>
typename World::Value bitwiseNot(World& w, typename World::Value v) {
    const typename World::Value n = toNumeric(w, v);
    if (n.isBigInt()) return w.bigIntComplement(n);
    return w.box(w.complement(w.numberOf(n)));
}

// 13.4's `++` and `--` of an answer of ToNumeric: ONE OF THE OPERAND'S OWN TYPE
// more or less. Spelling it `x + 1` instead is the mixing TypeError, which is
// why it is an operation here rather than a rewrite in lowering.
template <class World>
typename World::Value numericStep(World& w, typename World::Value v, bool up) {
    if (v.isBigInt()) return w.bigIntStepped(v, up);
    return w.box(w.stepped(w.toNumber(v), up));
}

}  // namespace bronze::runtime
