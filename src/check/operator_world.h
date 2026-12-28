#pragma once

#include "check/path_explorer.h"
#include "runtime/relational.h"

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace bronze::check {

// The world an operator's proof runs in: values whose bits are terms, what the
// runtime's templates (runtime/loose_eq.h, runtime/relational.h) ask of a
// World, and ECMA-262's own steps over the same values, a line for each.
//
// What a value holds beyond its bits is not modelled, only named: a string's
// text, a BigInt's integer, the number a text spells, the order of texts and
// integers and ToPrimitive's results are uninterpreted functions, the same ones
// for the runtime and the standard.

class OperatorWorld;

struct SymNumber {
    OperatorWorld* world = nullptr;
    PathExplorer::Node bits = 0;
    SymBool operator==(const SymNumber& o) const;  // as doubles
    SymBool operator<(const SymNumber& o) const;
    SymBool operator<=(const SymNumber& o) const;
};

// A Value whose bits are a term. The tests are runtime/value.h's.
struct SymValue {
    OperatorWorld* world = nullptr;
    PathExplorer::Node bits = 0;

    SymBool isNull() const;
    SymBool isUndefined() const;
    SymBool isHole() const;
    SymBool isNumber() const;
    SymBool isBool() const;
    SymBool asBool() const;
    SymBool isString() const;
    SymBool isSymbol() const;
    SymBool isBigInt() const;
    SymBool isObject() const;
};

// One call of ToPrimitive on an object: with which hint, and after how many
// others. What it answers may depend on all three, since the calls before it
// ran the program's own code.
struct Conversion {
    PathExplorer::Node object = 0;
    bool number = false;  // hint number; else no hint
    uint32_t order = 0;
    auto operator<=>(const Conversion&) const = default;
};

class OperatorWorld {
public:
    using Node = PathExplorer::Node;
    using Value = SymValue;
    using Number = SymNumber;
    struct Slot {
        SymValue value;
        SymValue get() const { return value; }
        void set(SymValue v) { value = v; }
    };
    struct Integer {
        Node value = 0;
    };
    // The TypeError a Symbol's ToNumber is.
    struct Raised {};

    explicit OperatorWorld(PathExplorer& explorer) : explorer_(explorer), ctx_(explorer.context()) {}

    // What the runtime's templates ask of their world.
    SymNumber toNumber(SymValue v);
    SymNumber numberOf(SymValue v);
    SymNumber constant(double d);
    SymNumber nan();
    SymBool isNaN(SymNumber n);
    SymValue number(double d);
    SymBool sameText(SymValue a, SymValue b);
    SymBool textLess(SymValue a, SymValue b);
    SymBool sameBits(SymValue a, SymValue b);
    SymBool sameBigInt(SymValue a, SymValue b);
    SymBool textToBigInt(SymValue v, Integer& out);
    SymBool bigIntIsInteger(SymValue v, const Integer& i);
    SymBool bigIntIsNumber(SymValue v, SymNumber n);
    SymBool bigIntLess(SymValue a, SymValue b);
    SymBool bigIntLessInteger(SymValue v, const Integer& i);
    SymBool integerLessBigInt(const Integer& i, SymValue v);
    SymBool bigIntLessNumber(SymValue v, SymNumber n);
    SymBool numberLessBigInt(SymNumber n, SymValue v);
    void toPrimitive(Slot& slot) { convert(slot, false); }
    void toPrimitiveNumber(Slot& slot) { convert(slot, true); }
    [[noreturn]] void noProgress();

    // The standard's side.
    enum class Type { Undefined, Null, Boolean, Number, String, Symbol, BigInt, Object };
    Type typeOf(SymValue v);
    bool isStrictlyEqual(SymValue x, SymValue y);
    bool isLooselyEqual(SymValue x, SymValue y);
    std::optional<bool> isLessThan(SymValue x, SymValue y, bool leftFirst);  // nullopt: undefined
    // 13.10.1's evaluation of `l < r`, `l > r`, `l <= r` and `l >= r`.
    bool relational(runtime::RelOp op, SymValue l, SymValue r);

    SymValue value(Node bits) { return SymValue{this, bits}; }
    SymBool truth(Node cond) { return SymBool{&explorer_, cond}; }
    // The calls of ToPrimitive, in order: what a program's own `valueOf` could
    // watch.
    const std::vector<Conversion>& conversions() const noexcept { return conversions_; }
    brass::verify::BVContext& context() const noexcept { return ctx_; }

    // `bits` is a value a program can hold (and, `primitive`, not an object).
    static Node isValue(brass::verify::BVContext& ctx, Node bits, bool primitive = false);
    // The shapes isValue is the union of, each of which a proof takes in turn:
    // with its tag a constant, what a value of one shape does is mostly folded
    // before the solver is asked. `given` gets what the bits alone do not say.
    static constexpr size_t kShapes = 9;
    static Node ofShape(brass::verify::BVContext& ctx, size_t shape, const std::string& name, Node& given);
    static const char* shapeName(size_t shape);
    // What a conversion answers, and that it is a primitive.
    static Node resultOf(brass::verify::BVContext& ctx, const Conversion& c);
    static Node conversionFacts(brass::verify::BVContext& ctx, const Conversion& c);
    // The terms for what a String or a BigInt value holds, and their order.
    static Node textOf(brass::verify::BVContext& ctx, Node bits);
    static Node integerOf(brass::verify::BVContext& ctx, Node bits);
    static Node textOrder(brass::verify::BVContext& ctx, Node textA, Node textB);
    static Node integerOrder(brass::verify::BVContext& ctx, Node a, Node b);

private:
    void convert(Slot& slot, bool number);

    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    std::vector<Conversion> conversions_;
};

}  // namespace bronze::check
