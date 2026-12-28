#pragma once

#include "check/path_explorer.h"
#include "runtime/arithmetic.h"
#include "runtime/relational.h"

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace bronze::check {

// The world an operator's proof runs in: values whose bits are terms, what the
// runtime's templates (runtime/loose_eq.h, runtime/relational.h,
// runtime/arithmetic.h) ask of a World, and ECMA-262's own steps over the same
// values, a line for each.
//
// What a value holds beyond its bits is not modelled, only named: a string's
// text, a BigInt's integer, the number a text spells, the text of a number, two
// texts joined, the order of texts and integers, the arithmetic of integers and
// ToPrimitive's results are uninterpreted functions, the same ones for the
// runtime and the standard. So are `**`, `+ - * /` of two Numbers neither of
// which is a constant, and `%` of two that are not both integers.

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
    uint32_t epoch = 0;  // how often the collector may have run before it was read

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
    // A root: what it holds is read anew by each get, wherever it was moved to.
    struct Slot {
        Slot(SymValue v) : value(v.world->held(v)) {}
        SymValue get() const { return value.world->value(value.bits); }
        void set(SymValue v) { value = v.world->held(v); }
        SymValue value;
    };
    struct Integer {
        Node value = 0;
    };
    // How an operator ends without an answer: a TypeError of its own, the
    // RangeError an operation of BigInts can be, or what the program's own code
    // threw out of the last conversion made.
    enum class Error { Type, Range, Thrown };
    static constexpr size_t kErrors = 3;
    struct Raised {
        Error error = Error::Type;
        Node value = 0;  // what a `throw` of the program's throws
    };

    // `before`: how many conversions the program has made already.
    explicit OperatorWorld(PathExplorer& explorer, uint32_t before = 0)
        : explorer_(explorer), ctx_(explorer.context()), before_(before) {}

    // How the conversions end, in the order the program makes them: one that
    // throws, or the primitive it answers. Without this, a conversion ends in
    // any way there is; with it, one past the last is `Unsettled`. The object
    // and the hint have no say in it here, so a proof that settles them has to
    // show that the two sides make the same conversions. Of `objects` only: a
    // path that converts something else is `NoObject`, for the proof to show
    // that there is none.
    struct Ending {
        bool throws = false;
        Node value = 0;
    };
    struct Unsettled {};
    struct NoObject {};
    void settle(const std::vector<Ending>* endings, const std::vector<Node>* objects) {
        endings_ = endings;
        objects_ = objects;
    }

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

    SymValue box(SymNumber n);
    template <runtime::ArithOp Op>
    SymNumber numberBinary(SymNumber a, SymNumber b) { return numberOperation(Op, a, b); }
    SymNumber negated(SymNumber n);
    SymNumber complement(SymNumber n);
    SymNumber stepped(SymNumber n, bool up);
    template <runtime::ArithOp Op>
    SymValue bigIntBinary(SymValue a, SymValue b) { return bigIntOperation(Op, a, b); }
    SymValue bigIntNegated(SymValue v);
    SymValue bigIntComplement(SymValue v);
    SymValue bigIntStepped(SymValue v, bool up);
    SymValue concat(SymValue a, SymValue b);
    [[noreturn]] void refuseSymbol() { throw Raised{}; }
    template <runtime::ArithOp Op>
    [[noreturn]] void refuseMixed(SymValue, SymValue) { throw Raised{}; }

    // The value a raise throws: the program's own, or what a conversion or the
    // operator threw, known by its kind and by how many conversions went before.
    SymValue thrownValue(const Raised& r);

    // The standard's side.
    enum class Type { Undefined, Null, Boolean, Number, String, Symbol, BigInt, Object };
    Type typeOf(SymValue v);
    bool isStrictlyEqual(SymValue x, SymValue y);
    bool isLooselyEqual(SymValue x, SymValue y);
    std::optional<bool> isLessThan(SymValue x, SymValue y, bool leftFirst);  // nullopt: undefined
    // 13.10.1's evaluation of `l < r`, `l > r`, `l <= r` and `l >= r`.
    bool relational(runtime::RelOp op, SymValue l, SymValue r);
    // 13.15.3 ApplyStringOrNumericBinaryOperator.
    SymValue applyBinary(runtime::ArithOp op, SymValue l, SymValue r);
    SymValue toNumeric(SymValue v);
    SymValue unaryMinus(SymValue v);
    SymValue bitwiseNot(SymValue v);
    // 13.4's update of an answer of ToNumeric.
    SymValue update(SymValue old, bool up);

    SymValue value(Node bits) { return SymValue{this, bits, epoch_}; }
    // Whatever allocates or runs the program's code may move every heap value
    // no Slot holds. Once `watchRoots` is called, using one read before that is
    // a failure of the proof; `held` is `v`, if it may still be used.
    void watchRoots() { watching_ = true; }
    void collected() { ++epoch_; }
    SymValue held(SymValue v);
    SymBool truth(Node cond) { return SymBool{&explorer_, cond}; }
    // The calls of ToPrimitive, in order: what a program's own `valueOf` could
    // watch.
    const std::vector<Conversion>& conversions() const noexcept { return conversions_; }
    // What was assumed of the terms made here, and what is to be of the texts
    // and integers they hold before answers are compared: no path turns on it.
    // Each holds whatever path made it.
    const std::vector<Node>& facts() const noexcept { return facts_; }
    const std::vector<Node>& contentFacts() const noexcept { return contentFacts_; }
    brass::verify::BVContext& context() const noexcept { return ctx_; }

    // `bits` is a value a program can hold (and, `primitive`, not an object).
    static Node isValue(brass::verify::BVContext& ctx, Node bits, bool primitive = false);
    // The shapes isValue is the union of, each of which a proof takes in turn:
    // with its tag a constant, what a value of one shape does is mostly folded
    // before the solver is asked. `given` gets what the bits alone do not say.
    static constexpr size_t kShapes = 9;
    static constexpr size_t kStringShape = 5;
    static constexpr size_t kObjectShape = 8;
    static Node ofShape(brass::verify::BVContext& ctx, size_t shape, const std::string& name, Node& given);
    static const char* shapeName(size_t shape);
    // Whether a conversion throws, and else what it answers, which is a
    // primitive (check/prove_to_primitive.h).
    static Node throwsOf(brass::verify::BVContext& ctx, const Conversion& c);
    static Node resultOf(brass::verify::BVContext& ctx, const Conversion& c);
    static Node conversionFacts(brass::verify::BVContext& ctx, const Conversion& c);
    // The terms for what a String or a BigInt value holds, and their order.
    static Node textOf(brass::verify::BVContext& ctx, Node bits);
    static Node integerOf(brass::verify::BVContext& ctx, Node bits);
    static Node textOrder(brass::verify::BVContext& ctx, Node textA, Node textB);
    static Node integerOrder(brass::verify::BVContext& ctx, Node a, Node b);
    static Node emptyText(brass::verify::BVContext& ctx) { return ctx.make_const(0, 64); }
    // Two answers a program cannot tell apart: one Number (one NaN), Strings of
    // one text, BigInts of one integer, or the same bits.
    static Node sameAnswer(brass::verify::BVContext& ctx, Node a, Node b);
    // `+ - * /` of two doubles (FAdd to FDiv), or a remainder of two integers
    // (URem, SRem), as an uninterpreted function: that it is the same one is
    // mostly all there is to ask. `facts` gets what is to be known of it
    // besides: what it is, where the solver can work it out from a constant;
    // and that a processor makes no NaN of its own but the canonical one, or
    // that with its sign set, and hands on those it is given, which is why
    // compiled code can keep the result as it is.
    static Node operation(brass::verify::BVContext& ctx, brass::verify::BVOp op, Node a, Node b, std::vector<Node>& facts);
    // Number::remainder and Number::exponentiate of two doubles.
    static Node remainder(brass::verify::BVContext& ctx, Node a, Node b, std::vector<Node>& facts);
    static Node power(brass::verify::BVContext& ctx, Node a, Node b);

private:
    void convert(Slot& slot, bool number);
    Node textIn(SymValue v) { return textOf(ctx_, held(v).bits); }
    Node integerIn(SymValue v) { return integerOf(ctx_, held(v).bits); }
    SymValue heapValue(uint64_t tag, const char* address, Node content);
    Node textOfPrimitive(SymValue v);
    SymValue stringOf(Node text);
    SymValue bigIntOf(Node integer);
    SymNumber numberOperation(runtime::ArithOp op, SymNumber a, SymNumber b);
    SymValue bigIntOperation(runtime::ArithOp op, SymValue a, SymValue b);
    SymValue integerOperation(runtime::ArithOp op, Node a, Node b);

    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    uint32_t before_;
    uint32_t epoch_ = 0;
    bool watching_ = false;
    std::vector<Conversion> conversions_;
    const std::vector<Ending>* endings_ = nullptr;
    const std::vector<Node>* objects_ = nullptr;
    std::vector<Node> facts_;
    std::vector<Node> contentFacts_;
};

}  // namespace bronze::check
