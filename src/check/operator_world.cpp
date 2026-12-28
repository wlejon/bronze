#include "check/operator_world.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"

#include <algorithm>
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
    if (v.isString()) return {this, ctx_.make_uf("text_to_number", {textIn(v)}, 64)};
    if (v.isUndefined()) return nan();
    if (v.isNull()) return constant(0.0);
    if (v.isBool()) return constant(v.asBool() ? 1.0 : 0.0);
    if (v.isSymbol()) throw Raised{};
    throw PathExplorer::PathFailure("ToNumber of a BigInt or an Object");
}

SymValue OperatorWorld::number(double d) { return value(constant(d).bits); }

SymBool OperatorWorld::sameText(SymValue a, SymValue b) {
    return truth(bin(ctx_, BVOp::Eq, textIn(a), textIn(b)));
}

SymBool OperatorWorld::textLess(SymValue a, SymValue b) {
    return truth(textOrder(ctx_, textIn(a), textIn(b)));
}

SymBool OperatorWorld::sameBits(SymValue a, SymValue b) { return truth(bin(ctx_, BVOp::Eq, held(a).bits, held(b).bits)); }

SymBool OperatorWorld::sameBigInt(SymValue a, SymValue b) {
    return truth(bin(ctx_, BVOp::Eq, integerIn(a), integerIn(b)));
}

SymBool OperatorWorld::textToBigInt(SymValue v, Integer& out) {
    const Node text = textIn(v);
    out.value = ctx_.make_uf("text_to_integer", {text}, 64);
    return truth(ctx_.make_uf("text_is_integer", {text}, 1));
}

SymBool OperatorWorld::bigIntIsInteger(SymValue v, const Integer& i) {
    return truth(bin(ctx_, BVOp::Eq, integerIn(v), i.value));
}

SymBool OperatorWorld::bigIntIsNumber(SymValue v, SymNumber n) {
    // Never for a NaN or an infinity, whose exponent bits are all ones.
    const Node finite = bin(ctx_, BVOp::Ne, ctx_.make_extract(n.bits, 62, 52), ctx_.make_const(0x7FF, 11));
    return truth(bin(ctx_, BVOp::And, finite, ctx_.make_uf("integer_is_number", {integerIn(v), n.bits}, 1)));
}

SymBool OperatorWorld::bigIntLess(SymValue a, SymValue b) {
    return truth(integerOrder(ctx_, integerIn(a), integerIn(b)));
}
SymBool OperatorWorld::bigIntLessInteger(SymValue v, const Integer& i) {
    return truth(integerOrder(ctx_, integerIn(v), i.value));
}
SymBool OperatorWorld::integerLessBigInt(const Integer& i, SymValue v) {
    return truth(integerOrder(ctx_, i.value, integerIn(v)));
}

SymBool OperatorWorld::bigIntLessNumber(SymValue v, SymNumber n) {
    if (isNaN(n)) throw PathExplorer::PathFailure("a BigInt compared with NaN");
    const Node finite = ctx_.make_uf("integer_less_number", {integerIn(v), n.bits}, 1);
    return truth(ctx_.make_ite(isInfinity(ctx_, n.bits, false), ctx_.make_const(1, 1),
                               ctx_.make_ite(isInfinity(ctx_, n.bits, true), ctx_.make_const(0, 1), finite)));
}
SymBool OperatorWorld::numberLessBigInt(SymNumber n, SymValue v) {
    if (isNaN(n)) throw PathExplorer::PathFailure("a BigInt compared with NaN");
    const Node finite = ctx_.make_uf("number_less_integer", {n.bits, integerIn(v)}, 1);
    return truth(ctx_.make_ite(isInfinity(ctx_, n.bits, true), ctx_.make_const(1, 1),
                               ctx_.make_ite(isInfinity(ctx_, n.bits, false), ctx_.make_const(0, 1), finite)));
}

Node OperatorWorld::resultOf(BVContext& c, const Conversion& of) {
    return c.make_uf(of.number ? "to_primitive_number" : "to_primitive", {of.object, c.make_const(of.order, 8)}, 64);
}

Node OperatorWorld::throwsOf(BVContext& c, const Conversion& of) {
    return c.make_uf(of.number ? "to_primitive_number_throws" : "to_primitive_throws",
                     {of.object, c.make_const(of.order, 8)}, 1);
}

Node OperatorWorld::conversionFacts(BVContext& c, const Conversion& of) {
    return bin(c, BVOp::Or, c.make_unary(BVOp::Not, hasTag(c, of.object, BRONZE_ABI_TAG_OBJECT), 1),
               isValue(c, resultOf(c, of), true));
}

void OperatorWorld::convert(Slot& slot, bool number) {
    const SymValue v = slot.get();
    if (!v.isObject()) throw PathExplorer::PathFailure("ToPrimitive of a primitive");
    const Conversion made{v.bits, number, before_ + static_cast<uint32_t>(conversions_.size())};
    conversions_.push_back(made);
    if (endings_) {
        if (std::find(objects_->begin(), objects_->end(), v.bits) == objects_->end()) throw NoObject{};
        if (made.order >= endings_->size()) throw Unsettled{};
        collected();
        const Ending& end = (*endings_)[made.order];
        if (end.throws) throw Raised{Error::Thrown};
        slot.set(value(end.value));
        return;
    }
    facts_.push_back(conversionFacts(ctx_, made));
    explorer_.assume(facts_.back());
    collected();
    if (truth(throwsOf(ctx_, made))) throw Raised{Error::Thrown};
    slot.set(value(resultOf(ctx_, made)));
}

SymValue OperatorWorld::thrownValue(const Raised& r) {
    if (r.value) return value(r.value);
    const Node made = ctx_.make_const(before_ + conversions_.size(), 32);
    const Node thrown = ctx_.make_uf("thrown", {ctx_.make_const(static_cast<uint64_t>(r.error), 32), made}, 64);
    facts_.push_back(isValue(ctx_, thrown));
    return value(thrown);
}

SymValue OperatorWorld::held(SymValue v) {
    if (!watching_ || v.epoch == epoch_) return v;
    const Node tag = ctx_.make_extract(v.bits, 63, BRONZE_ABI_VALUE_TAG_SHIFT);
    Node heap = ctx_.make_const(0, 1);
    for (const uint64_t t : {BRONZE_ABI_TAG_STRING, BRONZE_ABI_TAG_SYMBOL, BRONZE_ABI_TAG_BIGINT, BRONZE_ABI_TAG_OBJECT}) {
        heap = bin(ctx_, BVOp::Or, heap, bin(ctx_, BVOp::Eq, tag, ctx_.make_const(t, 64 - BRONZE_ABI_VALUE_TAG_SHIFT)));
    }
    if (truth(heap)) throw PathExplorer::PathFailure("a heap value is used after the collector may have moved it");
    return v;
}

// -- arithmetic -------------------------------------------------------------------

namespace {

using runtime::ArithOp;

const char* spelled(ArithOp op) {
    static constexpr const char* kNames[] = {"add",     "subtract", "multiply", "divide",     "remainder",  "power",
                                             "bit_and", "bit_or",   "bit_xor",  "shift_left", "shift_right", "shift_unsigned"};
    return kNames[static_cast<size_t>(op)];
}

Node isNaNBits(BVContext& c, Node bits) {
    return bin(c, BVOp::Ult, c.make_const(kInfinityBits, 64), c.make_binary(BVOp::And, bits, c.make_const(~kSignBit, 64), 64));
}

// A Number as values hold it: a NaN is the canonical one, or that with its sign
// changed, which is what an inline `-x` makes of it.
Node isHeldNumber(BVContext& c, Node bits) {
    const Node magnitude = c.make_binary(BVOp::And, bits, c.make_const(~kSignBit, 64), 64);
    return bin(c, BVOp::Or, bin(c, BVOp::Ule, magnitude, c.make_const(kInfinityBits, 64)),
               isBits(c, magnitude, BRONZE_ABI_CANONICAL_NAN_BITS));
}

// Every NaN as the one of the language: what an operation that is only named is
// asked of, for none can tell two NaNs apart.
Node oneNaN(BVContext& c, Node bits) {
    return c.make_ite(isNaNBits(c, bits), c.make_const(BRONZE_ABI_CANONICAL_NAN_BITS, 64), bits);
}

// |x| < 2^63, where a double's truncation is an int64.
Node fitsInt64(BVContext& c, Node bits) {
    return bin(c, BVOp::Ult, c.make_binary(BVOp::And, bits, c.make_const(~kSignBit, 64), 64),
               c.make_const(0x43E0000000000000ull, 64));
}
Node truncated32(BVContext& c, Node bits) { return c.make_extract(c.make_unary(BVOp::FpToSi, bits, 64), 31, 0); }

// 7.1.6 ToInt32: the truncation modulo 2^32, which past an int64 is only named.
Node toInt32(BVContext& c, Node bits) {
    return c.make_ite(fitsInt64(c, bits), truncated32(c, bits), c.make_uf("to_int32", {oneNaN(c, bits)}, 32));
}

// An int32 (or, `wide`, any int64) as a Number.
Node fromInteger(BVContext& c, Node i) { return c.make_unary(BVOp::SiToFp, i, 64); }

}  // namespace

Node OperatorWorld::remainder(BVContext& c, Node a, Node b, std::vector<Node>& facts) {
    const auto both = [&](Node x, Node y) { return bin(c, BVOp::And, x, y); };
    // Of an int32 that is not negative by one that is positive, the integers'.
    const auto whole = [&](Node n) {
        const Node exact = bin(c, BVOp::FEq, fromInteger(c, c.make_sext(truncated32(c, n), 32)), n);
        return both(fitsInt64(c, n), both(exact, bin(c, BVOp::Ult, n, c.make_const(kSignBit, 64))));
    };
    const Node ia = truncated32(c, a), ib = truncated32(c, b);
    const Node int32s = both(both(whole(a), whole(b)), bin(c, BVOp::Slt, c.make_const(0, 32), ib));
    const Node rest32 = fromInteger(c, c.make_sext(operation(c, BVOp::URem, ia, ib, facts), 32));
    // Of an int64 (-0 is none) by one that is neither 0 nor -1, the integers'
    // too, which has the dividend's sign; so does a zero.
    const auto wide = [&](Node n, Node i) {
        return both(bin(c, BVOp::Eq, fromInteger(c, i), n), bin(c, BVOp::Ne, i, c.make_const(INT64_MAX, 64)));
    };
    const Node la = c.make_unary(BVOp::FpToSi, a, 64), lb = c.make_unary(BVOp::FpToSi, b, 64);
    const Node divisor = both(bin(c, BVOp::Ne, lb, c.make_const(0, 64)), bin(c, BVOp::Ne, lb, c.make_const(~uint64_t{0}, 64)));
    const Node int64s = both(both(wide(a, la), wide(b, lb)), divisor);
    const Node rest64 = c.make_binary(BVOp::Or, fromInteger(c, operation(c, BVOp::SRem, la, lb, facts)),
                                      c.make_binary(BVOp::And, a, c.make_const(kSignBit, 64), 64), 64);
    return c.make_ite(int32s, rest32, c.make_ite(int64s, rest64, c.make_uf("number_remainder", {oneNaN(c, a), oneNaN(c, b)}, 64)));
}

Node OperatorWorld::operation(BVContext& c, BVOp op, Node a, Node b, std::vector<Node>& facts) {
    const uint32_t w = c.width(a);
    const auto known = [&](Node x) { return c.nodes()[x].op == BVOp::Const; };
    const auto both = [&](Node x, Node y) { return bin(c, BVOp::And, x, y); };
    const auto either = [&](Node x, Node y) { return bin(c, BVOp::Or, x, y); };
    const auto implies = [&](Node x, Node y) { return either(c.make_unary(BVOp::Not, x, 1), y); };
    if (op == BVOp::URem || op == BVOp::SRem) {
        const Node result = c.make_uf(op == BVOp::URem ? "unsigned_remainder" : "signed_remainder", {a, b}, w);
        if (known(b)) {
            facts.push_back(bin(c, BVOp::Eq, result, c.make_binary(op, a, b, w)));
        } else if (op == BVOp::SRem && w == 64) {
            // Of a dividend not negative and less than twice the divisor.
            const Node twice = c.make_binary(BVOp::Shl, b, c.make_const(1, 64), 64);
            const Node small = both(bin(c, BVOp::Slt, c.make_const(0, 64), b), bin(c, BVOp::Sle, b, c.make_const(uint64_t{1} << 61, 64)));
            const Node rest = c.make_ite(bin(c, BVOp::Ult, a, b), a, c.make_binary(BVOp::Sub, a, b, 64));
            facts.push_back(implies(both(small, bin(c, BVOp::Ult, a, twice)), bin(c, BVOp::Eq, result, rest)));
        }
        return result;
    }
    const Node made = c.make_uf(op == BVOp::FAdd   ? "number_add"
                                : op == BVOp::FSub ? "number_subtract"
                                : op == BVOp::FMul ? "number_multiply"
                                                   : "number_divide",
                                {a, b}, 64);
    // Of a NaN, a NaN, of whichever sign.
    const Node aNaN = c.make_binary(BVOp::Or, c.make_binary(BVOp::And, made, c.make_const(kSignBit, 64), 64),
                                    c.make_const(BRONZE_ABI_CANONICAL_NAN_BITS, 64), 64);
    const Node result = c.make_ite(either(isNaNBits(c, a), isNaNBits(c, b)), aNaN, made);
    facts.push_back(implies(both(isHeldNumber(c, a), isHeldNumber(c, b)), isHeldNumber(c, result)));
    // Those the solver can work out: x + x, a sum with a constant, and a
    // product with one that only moves the exponent or the sign.
    const auto scale = [&](Node x) {
        const uint64_t magnitude = c.nodes()[x].imm & ~kSignBit;
        return known(x) && (magnitude == 0x3FF0000000000000ull || magnitude == 0x4000000000000000ull || magnitude == 0x3FE0000000000000ull);
    };
    const bool worked = (known(a) && known(b)) || (op == BVOp::FMul   ? scale(a) || scale(b)
                                                   : op == BVOp::FDiv ? false
                                                                      : known(a) || known(b) || (op == BVOp::FAdd && a == b));
    if (worked) {
        const Node real = c.make_binary(op, a, b, 64);
        facts.push_back(either(bin(c, BVOp::Eq, result, real), both(isNaNBits(c, result), isNaNBits(c, real))));
    }
    return result;
}

Node OperatorWorld::power(BVContext& c, Node a, Node b) {
    return c.make_uf("number_power", {oneNaN(c, a), oneNaN(c, b)}, 64);
}

Node OperatorWorld::sameAnswer(BVContext& c, Node a, Node b) {
    const auto both = [&](Node x, Node y) { return bin(c, BVOp::And, x, y); };
    const auto either = [&](Node x, Node y) { return bin(c, BVOp::Or, x, y); };
    const Node nans = both(both(isNumberBits(c, a), isNumberBits(c, b)), both(isNaNBits(c, a), isNaNBits(c, b)));
    const Node texts = both(both(hasTag(c, a, BRONZE_ABI_TAG_STRING), hasTag(c, b, BRONZE_ABI_TAG_STRING)),
                            bin(c, BVOp::Eq, textOf(c, a), textOf(c, b)));
    const Node integers = both(both(hasTag(c, a, BRONZE_ABI_TAG_BIGINT), hasTag(c, b, BRONZE_ABI_TAG_BIGINT)),
                               bin(c, BVOp::Eq, integerOf(c, a), integerOf(c, b)));
    return either(either(bin(c, BVOp::Eq, a, b), nans), either(texts, integers));
}

SymValue OperatorWorld::box(SymNumber n) {
    return value(ctx_.make_ite(isNaNBits(ctx_, n.bits), nan().bits, n.bits));
}

SymNumber OperatorWorld::numberOperation(ArithOp op, SymNumber a, SymNumber b) {
    BVContext& c = ctx_;
    const auto as = [&](Node bits) { return SymNumber{this, bits}; };
    switch (op) {
        case ArithOp::Add: return as(operation(c, BVOp::FAdd, a.bits, b.bits, contentFacts_));
        case ArithOp::Sub: return as(operation(c, BVOp::FSub, a.bits, b.bits, contentFacts_));
        case ArithOp::Mul: return as(operation(c, BVOp::FMul, a.bits, b.bits, contentFacts_));
        case ArithOp::Div: return as(operation(c, BVOp::FDiv, a.bits, b.bits, contentFacts_));
        case ArithOp::Mod: return as(remainder(c, a.bits, b.bits, contentFacts_));
        case ArithOp::Pow: return as(power(c, a.bits, b.bits));
        default: break;
    }
    const Node x = toInt32(c, a.bits);
    const Node y = toInt32(c, b.bits);
    const Node count = c.make_binary(BVOp::And, y, c.make_const(31, 32), 32);
    switch (op) {
        case ArithOp::BitAnd: return as(fromInteger(c, c.make_binary(BVOp::And, x, y, 32)));
        case ArithOp::BitOr: return as(fromInteger(c, c.make_binary(BVOp::Or, x, y, 32)));
        case ArithOp::BitXor: return as(fromInteger(c, c.make_binary(BVOp::Xor, x, y, 32)));
        case ArithOp::Shl: return as(fromInteger(c, c.make_binary(BVOp::Shl, x, count, 32)));
        case ArithOp::Shr: return as(fromInteger(c, c.make_binary(BVOp::AShr, x, count, 32)));
        default: return as(fromInteger(c, c.make_zext(c.make_binary(BVOp::LShr, x, count, 32), 32)));
    }
}

SymNumber OperatorWorld::negated(SymNumber n) { return {this, ctx_.make_unary(BVOp::FNeg, n.bits, 64)}; }
SymNumber OperatorWorld::complement(SymNumber n) {
    return {this, fromInteger(ctx_, ctx_.make_unary(BVOp::Not, toInt32(ctx_, n.bits), 32))};
}
SymNumber OperatorWorld::stepped(SymNumber n, bool up) { return numberOperation(ArithOp::Add, n, constant(up ? 1.0 : -1.0)); }

Node OperatorWorld::textOfPrimitive(SymValue v) {
    if (v.isString()) return textIn(v);
    if (v.isNumber()) return ctx_.make_uf("number_text", {oneNaN(ctx_, v.bits)}, 64);
    if (v.isBigInt()) return ctx_.make_uf("integer_text", {integerIn(v)}, 64);
    if (v.isSymbol()) throw Raised{};
    if (v.isObject()) throw PathExplorer::PathFailure("ToString of an Object that was not converted");
    return ctx_.make_uf("word_text", {v.bits}, 64);  // true, false, null, undefined
}

// A new String or BigInt, wherever it is made.
SymValue OperatorWorld::heapValue(uint64_t tag, const char* address, Node content) {
    collected();
    return value(ctx_.make_concat(ctx_.make_const(tag, 64 - BRONZE_ABI_VALUE_TAG_SHIFT),
                                  ctx_.make_uf(address, {content}, BRONZE_ABI_VALUE_TAG_SHIFT)));
}
SymValue OperatorWorld::stringOf(Node text) {
    const SymValue made = heapValue(BRONZE_ABI_TAG_STRING, "string_address", text);
    contentFacts_.push_back(bin(ctx_, BVOp::Eq, textOf(ctx_, made.bits), text));
    return made;
}
SymValue OperatorWorld::bigIntOf(Node integer) {
    const SymValue made = heapValue(BRONZE_ABI_TAG_BIGINT, "bigint_address", integer);
    contentFacts_.push_back(bin(ctx_, BVOp::Eq, integerOf(ctx_, made.bits), integer));
    return made;
}

SymValue OperatorWorld::concat(SymValue a, SymValue b) {
    const Node ta = textOfPrimitive(a);
    const Node tb = textOfPrimitive(b);
    const Node joined = ctx_.make_uf("text_joined", {ta, tb}, 64);
    const Node empty = emptyText(ctx_);
    const auto joins = [&](Node one, Node other) {
        contentFacts_.push_back(bin(ctx_, BVOp::Or, bin(ctx_, BVOp::Ne, one, empty), bin(ctx_, BVOp::Eq, joined, other)));
    };
    joins(ta, tb);
    joins(tb, ta);
    return stringOf(joined);
}

SymValue OperatorWorld::integerOperation(ArithOp op, Node a, Node b) {
    // BigInt::unsignedRightShift throws a TypeError. The others can raise a
    // RangeError: a division by 0n, a negative exponent, an answer too large.
    if (op == ArithOp::UShr) throw Raised{};
    const std::string name = std::string("integer_") + spelled(op);
    if (truth(ctx_.make_uf(name + "_raises", {a, b}, 1))) throw Raised{Error::Range};
    return bigIntOf(ctx_.make_uf(name, {a, b}, 64));
}
SymValue OperatorWorld::bigIntOperation(ArithOp op, SymValue a, SymValue b) {
    if (!a.isBigInt() || !b.isBigInt()) throw PathExplorer::PathFailure("an operation of BigInts on something else");
    return integerOperation(op, integerIn(a), integerIn(b));
}
SymValue OperatorWorld::bigIntNegated(SymValue v) {
    return bigIntOf(ctx_.make_uf("integer_negated", {integerIn(v)}, 64));
}
SymValue OperatorWorld::bigIntComplement(SymValue v) {
    return bigIntOf(ctx_.make_uf("integer_complement", {integerIn(v)}, 64));
}
SymValue OperatorWorld::bigIntStepped(SymValue v, bool up) {
    const Node one = ctx_.make_const(1, 64);  // the integer 1, by name
    return integerOperation(up ? ArithOp::Add : ArithOp::Sub, integerIn(v), one);
}

void OperatorWorld::noProgress() { throw PathExplorer::PathFailure("no answer after every restart"); }

Node OperatorWorld::isValue(BVContext& c, Node bits, bool primitive) {
    Node any = isHeldNumber(c, bits);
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
        given = isHeldNumber(c, bits);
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

// ToNumeric(value).
SymValue OperatorWorld::toNumeric(SymValue v) {
    // 1. Let primValue be ? ToPrimitive(value, number).
    Slot slot{v};
    if (typeOf(v) == Type::Object) toPrimitiveNumber(slot);
    // 2. If primValue is a BigInt, return primValue.
    if (typeOf(slot.get()) == Type::BigInt) return slot.get();
    // 3. Return ? ToNumber(primValue), whose step 1 returns a Number as it is.
    if (typeOf(slot.get()) == Type::Number) return slot.get();
    return box(toNumber(slot.get()));
}

// ApplyStringOrNumericBinaryOperator(lVal, opText, rVal), a line for each step.
SymValue OperatorWorld::applyBinary(ArithOp op, SymValue l, SymValue r) {
    // 1. If opText is +, then
    if (op == ArithOp::Add) {
        const auto toPrimitiveOf = [&](SymValue v) {
            Slot slot{v};
            if (typeOf(v) == Type::Object) toPrimitive(slot);
            return slot.get();
        };
        // a. Let lPrim be ? ToPrimitive(lVal). b. Let rPrim be ? ToPrimitive(rVal).
        const SymValue lPrim = toPrimitiveOf(l);
        const SymValue rPrim = toPrimitiveOf(r);
        // c. If lPrim is a String or rPrim is a String, return the
        //    string-concatenation of ? ToString(lPrim) and ? ToString(rPrim).
        if (typeOf(lPrim) == Type::String || typeOf(rPrim) == Type::String) return concat(lPrim, rPrim);
        // d. Set lVal to lPrim. e. Set rVal to rPrim.
        l = lPrim;
        r = rPrim;
    }
    // 3. Let lNum be ? ToNumeric(lVal). 4. Let rNum be ? ToNumeric(rVal).
    const SymValue lNum = toNumeric(l);
    const SymValue rNum = toNumeric(r);
    // 5. If SameType(lNum, rNum) is false, throw a TypeError exception.
    const bool big = typeOf(lNum) == Type::BigInt;
    if (big != (typeOf(rNum) == Type::BigInt)) throw Raised{};
    // 6. If lNum is a BigInt, the operation of BigInt that opText names.
    if (big) return bigIntOperation(op, lNum, rNum);
    // 7, 8. Otherwise, the operation of Number that opText names.
    return box(numberOperation(op, {this, lNum.bits}, {this, rNum.bits}));
}

// UnaryExpression : - UnaryExpression.
SymValue OperatorWorld::unaryMinus(SymValue v) {
    const SymValue old = toNumeric(v);
    if (typeOf(old) == Type::BigInt) return bigIntNegated(old);
    return box(negated({this, old.bits}));
}

// UnaryExpression : ~ UnaryExpression.
SymValue OperatorWorld::bitwiseNot(SymValue v) {
    const SymValue old = toNumeric(v);
    if (typeOf(old) == Type::BigInt) return bigIntComplement(old);
    return box(complement({this, old.bits}));
}

// 13.4.2.1 to 13.4.5.1: Number::add or subtract of 1, BigInt::add or subtract
// of 1. Number::subtract(x, y) is Number::add(x, -y).
SymValue OperatorWorld::update(SymValue old, bool up) {
    if (typeOf(old) == Type::BigInt) return bigIntStepped(old, up);
    if (typeOf(old) != Type::Number) throw PathExplorer::PathFailure("an update of no numeric value");
    return box(numberOperation(ArithOp::Add, {this, old.bits}, constant(up ? 1.0 : -1.0)));
}

}  // namespace bronze::check
