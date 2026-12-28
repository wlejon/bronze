#include "check/operator_world.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"

#include <bit>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

namespace {

constexpr uint64_t kInfinityBits = 0x7FF0000000000000ull;
constexpr uint64_t kSignBit = 0x8000000000000000ull;

Node bin(BVContext& c, BVOp op, Node a, Node b) { return c.make_binary(op, a, b, 1); }
Node isBits(BVContext& c, Node bits, uint64_t want) { return bin(c, BVOp::Eq, bits, c.make_const(want, 64)); }
Node hasTag(BVContext& c, Node bits, uint64_t tag) {
    return bin(c, BVOp::Eq, c.make_extract(bits, 63, BRONZE_ABI_VALUE_TAG_SHIFT),
               c.make_const(tag, 64 - BRONZE_ABI_VALUE_TAG_SHIFT));
}
Node isNumberBits(BVContext& c, Node bits) {
    return bin(c, BVOp::Ule, bits, c.make_const(BRONZE_ABI_NUMBER_MAX_BITS, 64));
}
// The Number is +Infinity (or -Infinity) by its bits.
Node isInfinity(BVContext& c, Node bits, bool negative) {
    return isBits(c, bits, negative ? kInfinityBits | kSignBit : kInfinityBits);
}

}  // namespace

// -- runtime/value.h's tests ------------------------------------------------

SymBool SymValue::isNull() const { return world->truth(isBits(world->context(), bits, BRONZE_ABI_NULL_BITS)); }
SymBool SymValue::isUndefined() const {
    return world->truth(isBits(world->context(), bits, BRONZE_ABI_UNDEFINED_BITS));
}
SymBool SymValue::isHole() const { return world->truth(isBits(world->context(), bits, BRONZE_ABI_HOLE_BITS)); }
SymBool SymValue::isNumber() const { return world->truth(isNumberBits(world->context(), bits)); }
SymBool SymValue::isBool() const {
    BVContext& c = world->context();
    return world->truth(
        isBits(c, c.make_binary(BVOp::And, bits, c.make_const(~uint64_t{1}, 64), 64), BRONZE_ABI_FALSE_BITS));
}
SymBool SymValue::asBool() const { return world->truth(world->context().make_extract(bits, 0, 0)); }
SymBool SymValue::isString() const { return world->truth(hasTag(world->context(), bits, BRONZE_ABI_TAG_STRING)); }
SymBool SymValue::isSymbol() const { return world->truth(hasTag(world->context(), bits, BRONZE_ABI_TAG_SYMBOL)); }
SymBool SymValue::isBigInt() const { return world->truth(hasTag(world->context(), bits, BRONZE_ABI_TAG_BIGINT)); }
SymBool SymValue::isObject() const { return world->truth(hasTag(world->context(), bits, BRONZE_ABI_TAG_OBJECT)); }

SymBool SymNumber::operator==(const SymNumber& o) const {
    return world->truth(bin(world->context(), BVOp::FEq, bits, o.bits));
}
SymBool SymNumber::operator<(const SymNumber& o) const {
    return world->truth(bin(world->context(), BVOp::FLt, bits, o.bits));
}
SymBool SymNumber::operator<=(const SymNumber& o) const {
    return world->truth(bin(world->context(), BVOp::FLe, bits, o.bits));
}

// -- the world ----------------------------------------------------------------

Node OperatorWorld::textOf(BVContext& c, Node bits) { return c.make_uf("text", {bits}, 64); }
Node OperatorWorld::integerOf(BVContext& c, Node bits) { return c.make_uf("integer", {bits}, 64); }
Node OperatorWorld::textOrder(BVContext& c, Node a, Node b) { return c.make_uf("text_less", {a, b}, 1); }
Node OperatorWorld::integerOrder(BVContext& c, Node a, Node b) { return c.make_uf("integer_less", {a, b}, 1); }

SymNumber OperatorWorld::numberOf(SymValue v) {
    if (!v.isNumber()) throw PathExplorer::PathFailure("a value read as the Number it is not");
    return {this, v.bits};
}
SymNumber OperatorWorld::constant(double d) { return {this, ctx_.make_const(std::bit_cast<uint64_t>(d), 64)}; }
SymNumber OperatorWorld::nan() { return {this, ctx_.make_const(kInfinityBits | uint64_t{1} << 51, 64)}; }

SymBool OperatorWorld::isNaN(SymNumber n) {
    const Node magnitude = ctx_.make_binary(BVOp::And, n.bits, ctx_.make_const(~kSignBit, 64), 64);
    return truth(bin(ctx_, BVOp::Ult, ctx_.make_const(kInfinityBits, 64), magnitude));
}

SymNumber OperatorWorld::toNumber(SymValue v) {
    if (v.isNumber()) return {this, v.bits};
    if (v.isString()) return {this, ctx_.make_uf("text_to_number", {textOf(ctx_, v.bits)}, 64)};
    if (v.isUndefined()) return nan();
    if (v.isNull()) return constant(0.0);
    if (v.isBool()) return constant(v.asBool() ? 1.0 : 0.0);
    if (v.isSymbol()) throw Raised{};
    throw PathExplorer::PathFailure("ToNumber of a BigInt or an Object");
}

SymValue OperatorWorld::number(double d) { return value(constant(d).bits); }

SymBool OperatorWorld::sameText(SymValue a, SymValue b) {
    return truth(bin(ctx_, BVOp::Eq, textOf(ctx_, a.bits), textOf(ctx_, b.bits)));
}

SymBool OperatorWorld::textLess(SymValue a, SymValue b) {
    return truth(textOrder(ctx_, textOf(ctx_, a.bits), textOf(ctx_, b.bits)));
}

SymBool OperatorWorld::sameBits(SymValue a, SymValue b) { return truth(bin(ctx_, BVOp::Eq, a.bits, b.bits)); }

SymBool OperatorWorld::sameBigInt(SymValue a, SymValue b) {
    return truth(bin(ctx_, BVOp::Eq, integerOf(ctx_, a.bits), integerOf(ctx_, b.bits)));
}

SymBool OperatorWorld::textToBigInt(SymValue v, Integer& out) {
    const Node text = textOf(ctx_, v.bits);
    out.value = ctx_.make_uf("text_to_integer", {text}, 64);
    return truth(ctx_.make_uf("text_is_integer", {text}, 1));
}

SymBool OperatorWorld::bigIntIsInteger(SymValue v, const Integer& i) {
    return truth(bin(ctx_, BVOp::Eq, integerOf(ctx_, v.bits), i.value));
}

SymBool OperatorWorld::bigIntIsNumber(SymValue v, SymNumber n) {
    // Never for a NaN or an infinity, whose exponent bits are all ones.
    const Node finite = bin(ctx_, BVOp::Ne, ctx_.make_extract(n.bits, 62, 52), ctx_.make_const(0x7FF, 11));
    return truth(bin(ctx_, BVOp::And, finite, ctx_.make_uf("integer_is_number", {integerOf(ctx_, v.bits), n.bits}, 1)));
}

SymBool OperatorWorld::bigIntLess(SymValue a, SymValue b) {
    return truth(integerOrder(ctx_, integerOf(ctx_, a.bits), integerOf(ctx_, b.bits)));
}
SymBool OperatorWorld::bigIntLessInteger(SymValue v, const Integer& i) {
    return truth(integerOrder(ctx_, integerOf(ctx_, v.bits), i.value));
}
SymBool OperatorWorld::integerLessBigInt(const Integer& i, SymValue v) {
    return truth(integerOrder(ctx_, i.value, integerOf(ctx_, v.bits)));
}

SymBool OperatorWorld::bigIntLessNumber(SymValue v, SymNumber n) {
    if (isNaN(n)) throw PathExplorer::PathFailure("a BigInt compared with NaN");
    const Node finite = ctx_.make_uf("integer_less_number", {integerOf(ctx_, v.bits), n.bits}, 1);
    return truth(ctx_.make_ite(isInfinity(ctx_, n.bits, false), ctx_.make_const(1, 1),
                               ctx_.make_ite(isInfinity(ctx_, n.bits, true), ctx_.make_const(0, 1), finite)));
}
SymBool OperatorWorld::numberLessBigInt(SymNumber n, SymValue v) {
    if (isNaN(n)) throw PathExplorer::PathFailure("a BigInt compared with NaN");
    const Node finite = ctx_.make_uf("number_less_integer", {n.bits, integerOf(ctx_, v.bits)}, 1);
    return truth(ctx_.make_ite(isInfinity(ctx_, n.bits, true), ctx_.make_const(1, 1),
                               ctx_.make_ite(isInfinity(ctx_, n.bits, false), ctx_.make_const(0, 1), finite)));
}

Node OperatorWorld::resultOf(BVContext& c, const Conversion& of) {
    return c.make_uf(of.number ? "to_primitive_number" : "to_primitive", {of.object, c.make_const(of.order, 8)}, 64);
}

Node OperatorWorld::conversionFacts(BVContext& c, const Conversion& of) {
    return bin(c, BVOp::Or, c.make_unary(BVOp::Not, hasTag(c, of.object, BRONZE_ABI_TAG_OBJECT), 1),
               isValue(c, resultOf(c, of), true));
}

void OperatorWorld::convert(Slot& slot, bool number) {
    const SymValue v = slot.get();
    if (!v.isObject()) throw PathExplorer::PathFailure("ToPrimitive of a primitive");
    const Conversion made{v.bits, number, static_cast<uint32_t>(conversions_.size())};
    conversions_.push_back(made);
    explorer_.assume(conversionFacts(ctx_, made));
    slot.set(value(resultOf(ctx_, made)));
}

void OperatorWorld::noProgress() { throw PathExplorer::PathFailure("no answer after every restart"); }

Node OperatorWorld::isValue(BVContext& c, Node bits, bool primitive) {
    Node any = isNumberBits(c, bits);
    for (const uint64_t tag : {BRONZE_ABI_TAG_STRING, BRONZE_ABI_TAG_SYMBOL, BRONZE_ABI_TAG_BIGINT}) {
        any = bin(c, BVOp::Or, any, hasTag(c, bits, tag));
    }
    for (const uint64_t one :
         {BRONZE_ABI_FALSE_BITS, BRONZE_ABI_TRUE_BITS, BRONZE_ABI_NULL_BITS, BRONZE_ABI_UNDEFINED_BITS}) {
        any = bin(c, BVOp::Or, any, isBits(c, bits, one));
    }
    return primitive ? any : bin(c, BVOp::Or, any, hasTag(c, bits, BRONZE_ABI_TAG_OBJECT));
}

Node OperatorWorld::ofShape(BVContext& c, size_t shape, const std::string& name, Node& given) {
    constexpr uint64_t kOne[] = {BRONZE_ABI_FALSE_BITS, BRONZE_ABI_TRUE_BITS, BRONZE_ABI_NULL_BITS,
                                 BRONZE_ABI_UNDEFINED_BITS};
    constexpr uint64_t kTags[] = {BRONZE_ABI_TAG_STRING, BRONZE_ABI_TAG_SYMBOL, BRONZE_ABI_TAG_BIGINT,
                                  BRONZE_ABI_TAG_OBJECT};
    given = c.make_const(1, 1);
    if (shape == 0) {
        const Node bits = c.make_var(name, 64);
        given = isNumberBits(c, bits);
        return bits;
    }
    if (shape <= 4) return c.make_const(kOne[shape - 1], 64);
    // A heap value, whose address is a multiple of 8.
    return c.make_concat(c.make_const(kTags[shape - 5], 64 - BRONZE_ABI_VALUE_TAG_SHIFT),
                         c.make_concat(c.make_var(name, BRONZE_ABI_VALUE_TAG_SHIFT - 3), c.make_const(0, 3)));
}

const char* OperatorWorld::shapeName(size_t shape) {
    static constexpr const char* kNames[kShapes] = {"a Number", "false",    "true",     "null",     "undefined",
                                                    "a String", "a Symbol", "a BigInt", "an Object"};
    return kNames[shape];
}

// -- the standard ----------------------------------------------------------------

OperatorWorld::Type OperatorWorld::typeOf(SymValue v) {
    if (truth(isBits(ctx_, v.bits, BRONZE_ABI_UNDEFINED_BITS))) return Type::Undefined;
    if (truth(isBits(ctx_, v.bits, BRONZE_ABI_NULL_BITS))) return Type::Null;
    if (truth(bin(ctx_, BVOp::Or, isBits(ctx_, v.bits, BRONZE_ABI_TRUE_BITS),
                  isBits(ctx_, v.bits, BRONZE_ABI_FALSE_BITS)))) {
        return Type::Boolean;
    }
    if (truth(hasTag(ctx_, v.bits, BRONZE_ABI_TAG_STRING))) return Type::String;
    if (truth(hasTag(ctx_, v.bits, BRONZE_ABI_TAG_SYMBOL))) return Type::Symbol;
    if (truth(hasTag(ctx_, v.bits, BRONZE_ABI_TAG_BIGINT))) return Type::BigInt;
    if (truth(hasTag(ctx_, v.bits, BRONZE_ABI_TAG_OBJECT))) return Type::Object;
    if (truth(isNumberBits(ctx_, v.bits))) return Type::Number;
    throw PathExplorer::PathFailure("a value of no type");
}

// IsStrictlyEqual(x, y).
bool OperatorWorld::isStrictlyEqual(SymValue x, SymValue y) {
    const Type type = typeOf(x);
    // 1. If SameType(x, y) is false, return false.
    if (type != typeOf(y)) return false;
    switch (type) {
        // 2. If x is a Number, return Number::equal(x, y).
        case Type::Number: return SymNumber{this, x.bits} == SymNumber{this, y.bits};
        // 3. Return SameValueNonNumber(x, y).
        case Type::Undefined:
        case Type::Null: return true;
        case Type::BigInt: return sameBigInt(x, y);
        case Type::String: return sameText(x, y);
        case Type::Boolean:  // both true or both false: one value has one pattern of bits
        case Type::Symbol:
        case Type::Object: return sameBits(x, y);
    }
    return false;
}

// IsLooselyEqual(x, y), a line for each step.
bool OperatorWorld::isLooselyEqual(SymValue x, SymValue y) {
    const Type tx = typeOf(x);
    const Type ty = typeOf(y);
    const auto booleanToNumber = [&](SymValue v) {
        return number(truth(isBits(ctx_, v.bits, BRONZE_ABI_TRUE_BITS)) ? 1.0 : 0.0);
    };
    const auto toPrimitiveOf = [&](SymValue v) {
        Slot slot{v};
        toPrimitive(slot);
        return slot.get();
    };
    const auto convertible = [](Type t) {
        return t == Type::String || t == Type::Number || t == Type::BigInt || t == Type::Symbol;
    };
    // 1. If SameType(x, y) is true, return IsStrictlyEqual(x, y).
    if (tx == ty) return isStrictlyEqual(x, y);
    // 2. If x is null and y is undefined, return true.
    if (tx == Type::Null && ty == Type::Undefined) return true;
    // 3. If x is undefined and y is null, return true.
    if (tx == Type::Undefined && ty == Type::Null) return true;
    // 4. (An object with [[IsHTMLDDA]]: there is none.)
    // 5. If x is a Number and y is a String, return ! IsLooselyEqual(x, ! ToNumber(y)).
    if (tx == Type::Number && ty == Type::String) return SymNumber{this, x.bits} == toNumber(y);
    // 6. If x is a String and y is a Number, return ! IsLooselyEqual(! ToNumber(x), y).
    if (tx == Type::String && ty == Type::Number) return toNumber(x) == SymNumber{this, y.bits};
    // 7. If x is a BigInt and y is a String, then
    if (tx == Type::BigInt && ty == Type::String) {
        // a. Let n be StringToBigInt(y). b. If n is undefined, return false.
        Integer n;
        if (!textToBigInt(y, n)) return false;
        // c. Return ! IsLooselyEqual(x, n).
        return bigIntIsInteger(x, n);
    }
    // 8. If x is a String and y is a BigInt, return ! IsLooselyEqual(y, x).
    if (tx == Type::String && ty == Type::BigInt) return isLooselyEqual(y, x);
    // 9. If x is a Boolean, return ! IsLooselyEqual(! ToNumber(x), y).
    if (tx == Type::Boolean) return isLooselyEqual(booleanToNumber(x), y);
    // 10. If y is a Boolean, return ! IsLooselyEqual(x, ! ToNumber(y)).
    if (ty == Type::Boolean) return isLooselyEqual(x, booleanToNumber(y));
    // 11. If x is a String, a Number, a BigInt or a Symbol and y is an Object,
    //     return ! IsLooselyEqual(x, ? ToPrimitive(y)).
    if (convertible(tx) && ty == Type::Object) return isLooselyEqual(x, toPrimitiveOf(y));
    // 12. If x is an Object and y is a String, a Number, a BigInt or a Symbol,
    //     return ! IsLooselyEqual(? ToPrimitive(x), y).
    if (tx == Type::Object && convertible(ty)) return isLooselyEqual(toPrimitiveOf(x), y);
    // 13. If x is a BigInt and y is a Number, or x is a Number and y is a BigInt:
    //     a. if either is not finite, return false; b. if R(x) = R(y), true.
    if (tx == Type::BigInt && ty == Type::Number) return bigIntIsNumber(x, {this, y.bits});
    if (tx == Type::Number && ty == Type::BigInt) return bigIntIsNumber(y, {this, x.bits});
    // 14. Return false.
    return false;
}

// IsLessThan(x, y, LeftFirst), a line for each step.
std::optional<bool> OperatorWorld::isLessThan(SymValue x, SymValue y, bool leftFirst) {
    // ToPrimitive(v, number): an Object is converted, anything else is itself.
    const auto toPrimitiveOf = [&](SymValue v) {
        Slot slot{v};
        if (typeOf(v) == Type::Object) toPrimitiveNumber(slot);
        return slot.get();
    };
    SymValue px;
    SymValue py;
    // 1. If LeftFirst is true, then px is ? ToPrimitive(x, number) and then py
    //    is ? ToPrimitive(y, number).
    // 2. Else, py first and then px.
    if (leftFirst) {
        px = toPrimitiveOf(x);
        py = toPrimitiveOf(y);
    } else {
        py = toPrimitiveOf(y);
        px = toPrimitiveOf(x);
    }
    const Type tx = typeOf(px);
    const Type ty = typeOf(py);
    // 3. If px is a String and py is a String, their order by code unit.
    if (tx == Type::String && ty == Type::String) return textLess(px, py);
    // 4. Else,
    //   a. If px is a BigInt and py is a String, let ny be StringToBigInt(py);
    //      if undefined, return undefined; return BigInt::lessThan(px, ny).
    if (tx == Type::BigInt && ty == Type::String) {
        Integer ny;
        if (!textToBigInt(py, ny)) return std::nullopt;
        return bigIntLessInteger(px, ny);
    }
    //   b. If px is a String and py is a BigInt, likewise.
    if (tx == Type::String && ty == Type::BigInt) {
        Integer nx;
        if (!textToBigInt(px, nx)) return std::nullopt;
        return integerLessBigInt(nx, py);
    }
    //   d. Let nx be ? ToNumeric(px). e. Let ny be ? ToNumeric(py).
    SymNumber nx;
    SymNumber ny;
    if (tx != Type::BigInt) nx = toNumber(px);
    if (ty != Type::BigInt) ny = toNumber(py);
    //   f. If SameType(nx, ny): i. Number::lessThan(nx, ny), which is undefined
    //      for a NaN on either side; ii. BigInt::lessThan(nx, ny).
    if (tx != Type::BigInt && ty != Type::BigInt) {
        if (isNaN(nx) || isNaN(ny)) return std::nullopt;
        return nx < ny;
    }
    if (tx == Type::BigInt && ty == Type::BigInt) return bigIntLess(px, py);
    //   g. One is a BigInt and the other a Number.
    const bool numberLeft = ty == Type::BigInt;
    const SymNumber n = numberLeft ? nx : ny;
    const auto is = [&](bool negative) { return bool(truth(isInfinity(ctx_, n.bits, negative))); };
    //   h. If nx or ny is NaN, return undefined.
    if (isNaN(n)) return std::nullopt;
    //   i. If nx is -Infinity or ny is +Infinity, return true.
    if (is(numberLeft)) return true;
    //   j. If nx is +Infinity or ny is -Infinity, return false.
    if (is(!numberLeft)) return false;
    //   k. If R(nx) < R(ny), return true; otherwise return false.
    return numberLeft ? numberLessBigInt(n, py) : bigIntLessNumber(px, n);
}

bool OperatorWorld::relational(runtime::RelOp op, SymValue l, SymValue r) {
    switch (op) {
        // Let r be ? IsLessThan(lVal, rVal, true). If undefined, false; else r.
        case runtime::RelOp::Less: return isLessThan(l, r, true).value_or(false);
        // Let r be ? IsLessThan(rVal, lVal, false). If undefined, false; else r.
        case runtime::RelOp::Greater: return isLessThan(r, l, false).value_or(false);
        // Let r be ? IsLessThan(rVal, lVal, false). If true or undefined, false; else true.
        case runtime::RelOp::LessEqual: return !isLessThan(r, l, false).value_or(true);
        // Let r be ? IsLessThan(lVal, rVal, true). If true or undefined, false; else true.
        case runtime::RelOp::GreaterEqual: return !isLessThan(l, r, true).value_or(true);
    }
    return false;
}

}  // namespace bronze::check
