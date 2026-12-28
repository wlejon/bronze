#pragma once

#include "check/operator_world.h"
#include "check/prove_operators.h"
#include "runtime/to_primitive.h"

#include <functional>
#include <optional>
#include <vector>

namespace bronze::check {

// The world ToPrimitive's proof runs in (runtime/to_primitive.h), and 7.1.1's
// own steps over the same values.
//
// What an object's properties hold and what its methods answer is the
// program's: every read and call answers some value, or throws, whichever by
// how many came before it, so nothing is supposed of one from another. What a
// program can see of the conversion is the list of them, in order, each with
// all it was given.
struct PrimitiveStep {
    enum class What { Read, Call };
    What what = What::Read;
    runtime::PrimitiveMethod property{};  // of a read
    PathExplorer::Node object = 0;        // read from, or `this`
    PathExplorer::Node method = 0;        // called
    std::optional<runtime::ToPrimitiveHint> hint;
    bool operator==(const PrimitiveStep&) const = default;
};

class PrimitiveWorld {
public:
    using Value = SymValue;
    using Slot = OperatorWorld::Slot;
    using Hint = runtime::ToPrimitiveHint;

    explicit PrimitiveWorld(PathExplorer& explorer) : explorer_(explorer), values_(explorer) {}

    SymValue read(Slot& object, runtime::PrimitiveMethod property);
    SymBool isCallable(SymValue v);
    SymValue call(Slot& method, Slot& object) { return called(method, object, std::nullopt); }
    SymValue call(Slot& method, Slot& object, Hint hint) { return called(method, object, hint); }
    [[noreturn]] void refuseMethod() { throw OperatorWorld::Raised{}; }
    [[noreturn]] void refuseObject() { throw OperatorWorld::Raised{}; }

    // The standard's side: ToPrimitive(input, preferredType), and
    // OrdinaryToPrimitive(O, hint).
    SymValue standardToPrimitive(SymValue input, Hint preferred);
    SymValue standardOrdinary(SymValue object, bool string);

    const std::vector<PrimitiveStep>& steps() const noexcept { return steps_; }
    OperatorWorld& values() noexcept { return values_; }

private:
    SymValue called(Slot& method, Slot& object, std::optional<Hint> hint);
    SymValue answered(const PrimitiveStep& step);

    PathExplorer& explorer_;
    OperatorWorld values_;
    std::vector<PrimitiveStep> steps_;
};

using PrimitiveBody = std::function<SymValue(PrimitiveWorld&, SymValue, runtime::ToPrimitiveHint)>;

// `body` against `standard`, for every value and hint: on every path they read
// and call the same things in the same order with the same arguments, and give
// one answer, raise a TypeError both, or pass on what the same step threw.
OperatorProof proveToPrimitive(const PrimitiveBody& body, const PrimitiveBody& standard, bool raw = false);

}  // namespace bronze::check
