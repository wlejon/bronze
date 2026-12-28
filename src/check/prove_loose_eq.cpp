#include "check/prove_loose_eq.h"

#include "abi/bronze_abi.h"
#include "abi/bronze_abi_layout.h"

#include <bit>
#include <cstdio>

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;

namespace {

Node bin(BVContext& c, BVOp op, Node a, Node b) { return c.make_binary(op, a, b, 1); }
Node isBits(BVContext& c, Node bits, uint64_t want) { return bin(c, BVOp::Eq, bits, c.make_const(want, 64)); }
Node hasTag(BVContext& c, Node bits, uint64_t tag) {
    return bin(c, BVOp::Eq, c.make_extract(bits, 63, BRONZE_ABI_VALUE_TAG_SHIFT),
               c.make_const(tag, 64 - BRONZE_ABI_VALUE_TAG_SHIFT));
}
Node isNumberBits(BVContext& c, Node bits) {
    return bin(c, BVOp::Ule, bits, c.make_const(BRONZE_ABI_NUMBER_MAX_BITS, 64));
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

// -- the world ----------------------------------------------------------------

Node LooseEqWorld::textOf(Node bits) { return ctx_.make_uf("text", {bits}, 64); }
Node LooseEqWorld::integerOf(Node bits) { return ctx_.make_uf("integer", {bits}, 64); }

SymNumber LooseEqWorld::toNumber(SymValue v) {
    if (v.isNumber()) return {this, v.bits};
    if (v.isString()) return {this, ctx_.make_uf("text_to_number", {textOf(v.bits)}, 64)};
    throw PathExplorer::PathFailure("ToNumber of neither a Number nor a String");
}

SymValue LooseEqWorld::number(double d) { return value(ctx_.make_const(std::bit_cast<uint64_t>(d), 64)); }

SymBool LooseEqWorld::sameText(SymValue a, SymValue b) {
    return truth(bin(ctx_, BVOp::Eq, textOf(a.bits), textOf(b.bits)));
}

SymBool LooseEqWorld::sameBits(SymValue a, SymValue b) { return truth(bin(ctx_, BVOp::Eq, a.bits, b.bits)); }

SymBool LooseEqWorld::sameBigInt(SymValue a, SymValue b) {
    return truth(bin(ctx_, BVOp::Eq, integerOf(a.bits), integerOf(b.bits)));
}

SymBool LooseEqWorld::textToBigInt(SymValue v, Integer& out) {
    const Node text = textOf(v.bits);
    out.value = ctx_.make_uf("text_to_integer", {text}, 64);
    return truth(ctx_.make_uf("text_is_integer", {text}, 1));
}

SymBool LooseEqWorld::bigIntIsInteger(SymValue v, const Integer& i) {
    return truth(bin(ctx_, BVOp::Eq, integerOf(v.bits), i.value));
}

SymBool LooseEqWorld::bigIntIsNumber(SymValue v, SymNumber n) {
    // Never for a NaN or an infinity, whose exponent bits are all ones.
    const Node finite = bin(ctx_, BVOp::Ne, ctx_.make_extract(n.bits, 62, 52), ctx_.make_const(0x7FF, 11));
    return truth(bin(ctx_, BVOp::And, finite, ctx_.make_uf("integer_is_number", {integerOf(v.bits), n.bits}, 1)));
}

void LooseEqWorld::toPrimitive(Slot& slot) {
    const SymValue v = slot.get();
    if (!v.isObject()) throw PathExplorer::PathFailure("ToPrimitive of a primitive");
    conversions_.push_back(v.bits);
    explorer_.assume(conversionFacts(ctx_, v.bits));
    slot.set(value(ctx_.make_uf("to_primitive", {v.bits}, 64)));
}

void LooseEqWorld::noProgress() { throw PathExplorer::PathFailure("no answer after every restart"); }

Node LooseEqWorld::isValue(BVContext& c, Node bits, bool primitive) {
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

Node LooseEqWorld::ofShape(BVContext& c, size_t shape, const std::string& name, Node& given) {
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

const char* LooseEqWorld::shapeName(size_t shape) {
    static constexpr const char* kNames[kShapes] = {"a Number", "false",    "true",     "null",     "undefined",
                                                    "a String", "a Symbol", "a BigInt", "an Object"};
    return kNames[shape];
}

Node LooseEqWorld::conversionFacts(BVContext& c, Node bits) {
    return bin(c, BVOp::Or, c.make_unary(BVOp::Not, hasTag(c, bits, BRONZE_ABI_TAG_OBJECT), 1),
               isValue(c, c.make_uf("to_primitive", {bits}, 64), true));
}

// -- the standard ----------------------------------------------------------------

LooseEqWorld::Type LooseEqWorld::typeOf(SymValue v) {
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
bool LooseEqWorld::isStrictlyEqual(SymValue x, SymValue y) {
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
bool LooseEqWorld::isLooselyEqual(SymValue x, SymValue y) {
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

// -- the runtime's proof ----------------------------------------------------------

void EqualityProof::add(const PathExplorer::Stats& s) {
    stats.paths += s.paths;
    stats.queries += s.queries;
    stats.ruledOut += s.ruledOut;
    stats.undecided += s.undecided;
    stats.proofSteps += s.proofSteps;
}

namespace {

// One pair of shapes.
void proveShapes(const LooseEqBody& body, bool raw, size_t shapeA, size_t shapeB, EqualityProof& proof) {
    BVContext ctx(raw);
    Node givenA = 0;
    Node givenB = 0;
    const Node a = LooseEqWorld::ofShape(ctx, shapeA, "a", givenA);
    const Node b = LooseEqWorld::ofShape(ctx, shapeB, "b", givenB);
    PathExplorer explorer(ctx, bin(ctx, BVOp::And, givenA, givenB));

    const auto fail = [&](const std::string& what) {
        if (!proof.failure.empty()) return;
        const SolveOutcome shown = solve_nonzero(ctx, explorer.pathCondition(), 50000);
        char operands[96] = "";
        if (shown.status == SolveOutcome::Sat && shown.model.size() >= ctx.vars().size()) {
            std::snprintf(operands, sizeof operands, ": %016llx, %016llx",
                          static_cast<unsigned long long>(ctx.eval_concrete(a, shown.model)),
                          static_cast<unsigned long long>(ctx.eval_concrete(b, shown.model)));
        }
        proof.failure = what + " (" + LooseEqWorld::shapeName(shapeA) + " == " + LooseEqWorld::shapeName(shapeB) +
                        operands + ")";
    };
    const bool all = explorer.explore([&] {
        try {
            LooseEqWorld ours(explorer);
            LooseEqWorld standards(explorer);
            LooseEqWorld::Slot sa{ours.value(a)};
            LooseEqWorld::Slot sb{ours.value(b)};
            const bool got = body(ours, sa, sb);
            const bool want = standards.isLooselyEqual(standards.value(a), standards.value(b));
            if (got != want) fail(want ? "false where the standard says true" : "true where the standard says false");
            if (ours.conversions() != standards.conversions()) fail("another object is converted");
            // One uninterpreted ToPrimitive stands for one call of it.
            if (standards.conversions().size() > 1) fail("two conversions on one path");
        } catch (const PathExplorer::PathFailure& e) {
            fail(e.what());
        }
    });
    if (!all && proof.failure.empty()) proof.failure = "too many paths";
    proof.add(explorer.stats());
}

}  // namespace

EqualityProof proveLooselyEqual(const LooseEqBody& body, bool raw) {
    EqualityProof proof;
    for (size_t pair = 0; pair < LooseEqWorld::kShapes * LooseEqWorld::kShapes && proof.failure.empty(); ++pair) {
        proveShapes(body, raw, pair / LooseEqWorld::kShapes, pair % LooseEqWorld::kShapes, proof);
    }
    proof.proven = proof.failure.empty();
    return proof;
}

EqualityProof proveRuntimeLooselyEqual(bool raw) {
    return proveLooselyEqual(
        [](LooseEqWorld& w, LooseEqWorld::Slot& a, LooseEqWorld::Slot& b) { return runtime::looselyEqual(w, a, b); },
        raw);
}

}  // namespace bronze::check
