#pragma once

#include "check/path_explorer.h"
#include "runtime/loose_eq.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace brass {
class Function;
}

namespace bronze::check {

// `==` against ECMA-262's IsLooselyEqual, for every pair of values.
//
// Two proofs meet at the same transcription of the standard (LooseEqWorld::
// isLooselyEqual below, step for step):
//   - the runtime's: runtime/loose_eq.h, the source `==` runs, is executed
//     beside the standard's steps on symbolic values, and on every path the two
//     give one answer and convert the same object, once;
//   - the compiler's: the machine IR a function with `==` in it compiles to,
//     its inline tests and stubs included, returns what the standard says, with
//     a call of the runtime standing for what the first proof established.
//
// What a value holds beyond its bits is not modelled, only named: a string's
// text, a BigInt's integer, the number a text spells and ToPrimitive's result
// are uninterpreted functions, the same ones on both sides. Taken as given are
// so the conversions themselves (rtToNumber, rtStringToBigInt, the BigInt
// compares, StringHeader::equals, rtToPrimitive), the string header facts
// stringFacts states, and that no hole reaches an operator.

class LooseEqWorld;

struct SymNumber {
    LooseEqWorld* world = nullptr;
    PathExplorer::Node bits = 0;
    SymBool operator==(const SymNumber& o) const;  // Number::equal
};

// A Value whose bits are a term. The tests are runtime/value.h's.
struct SymValue {
    LooseEqWorld* world = nullptr;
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

class LooseEqWorld {
public:
    using Node = PathExplorer::Node;
    struct Slot {
        SymValue value;
        SymValue get() const { return value; }
        void set(SymValue v) { value = v; }
    };
    struct Integer {
        Node value = 0;
    };

    explicit LooseEqWorld(PathExplorer& explorer) : explorer_(explorer), ctx_(explorer.context()) {}

    // What runtime/loose_eq.h asks of its world.
    SymNumber toNumber(SymValue v);
    SymValue number(double d);
    SymBool sameText(SymValue a, SymValue b);
    SymBool sameBits(SymValue a, SymValue b);
    SymBool sameBigInt(SymValue a, SymValue b);
    SymBool textToBigInt(SymValue v, Integer& out);
    SymBool bigIntIsInteger(SymValue v, const Integer& i);
    SymBool bigIntIsNumber(SymValue v, SymNumber n);
    void toPrimitive(Slot& slot);
    [[noreturn]] void noProgress();

    // The standard's side.
    enum class Type { Undefined, Null, Boolean, Number, String, Symbol, BigInt, Object };
    Type typeOf(SymValue v);
    bool isStrictlyEqual(SymValue x, SymValue y);
    bool isLooselyEqual(SymValue x, SymValue y);

    SymValue value(Node bits) { return SymValue{this, bits}; }
    SymBool truth(Node cond) { return SymBool{&explorer_, cond}; }
    // The objects ToPrimitive was called on, in order: what a program's own
    // `valueOf` could watch.
    std::vector<Node>& conversions() noexcept { return conversions_; }
    brass::verify::BVContext& context() const noexcept { return ctx_; }

    // `bits` is a value a program can hold (and, `primitive`, not an object).
    static Node isValue(brass::verify::BVContext& ctx, Node bits, bool primitive = false);
    // The shapes isValue is the union of, each of which a proof takes in turn:
    // with its tag a constant, what a value of one shape does is mostly folded
    // before the solver is asked. `given` gets what the bits alone do not say.
    static constexpr size_t kShapes = 9;
    static Node ofShape(brass::verify::BVContext& ctx, size_t shape, const std::string& name, Node& given);
    static const char* shapeName(size_t shape);
    // ToPrimitive answers a primitive.
    static Node conversionFacts(brass::verify::BVContext& ctx, Node bits);

private:
    Node textOf(Node bits);
    Node integerOf(Node bits);

    PathExplorer& explorer_;
    brass::verify::BVContext& ctx_;
    std::vector<Node> conversions_;
};

struct EqualityProof {
    bool proven = false;
    PathExplorer::Stats stats;
    // Not proven: two operands that show it, or what could not be decided.
    std::string failure;

    void add(const PathExplorer::Stats& s);
};

// An implementation of `==` over LooseEqWorld against the standard's steps.
// `raw` builds the queries without the solver's own rewrites.
using LooseEqBody = std::function<bool(LooseEqWorld&, LooseEqWorld::Slot&, LooseEqWorld::Slot&)>;
EqualityProof proveLooselyEqual(const LooseEqBody& body, bool raw = false);

// The runtime's own.
EqualityProof proveRuntimeLooselyEqual(bool raw = false);

// A compiled function of `paramCount` untyped parameters that returns a
// boolean, against what the standard makes of it: `meaning` answers through the
// world's isLooselyEqual and isStrictlyEqual.
using EqualityMeaning = std::function<bool(LooseEqWorld&, const std::vector<SymValue>&)>;
EqualityProof proveCompiledEquality(const brass::Function& mir, size_t firstSourceParam, size_t paramCount,
                                    const EqualityMeaning& meaning, bool raw = false);

}  // namespace bronze::check
