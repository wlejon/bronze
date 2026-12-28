#include "check/prove_to_primitive.h"

#include "abi/bronze_abi.h"

namespace bronze::check {

using namespace brass::verify;
using Node = PathExplorer::Node;
using runtime::PrimitiveMethod;
using runtime::ToPrimitiveHint;

SymValue PrimitiveWorld::answered(const PrimitiveStep& step) {
    BVContext& c = values_.context();
    const Node order = c.make_const(steps_.size(), 8);
    steps_.push_back(step);
    values_.collected();
    if (values_.truth(c.make_uf("step_throws", {order}, 1))) throw OperatorWorld::Raised{OperatorWorld::Error::Thrown};
    const Node answer = c.make_uf("step_answer", {order}, 64);
    explorer_.assume(OperatorWorld::isValue(c, answer));
    return values_.value(answer);
}

SymValue PrimitiveWorld::read(Slot& object, PrimitiveMethod property) {
    PrimitiveStep step;
    step.what = PrimitiveStep::What::Read;
    step.property = property;
    step.object = values_.held(object.get()).bits;
    return answered(step);
}

SymValue PrimitiveWorld::called(Slot& method, Slot& object, std::optional<Hint> hint) {
    PrimitiveStep step;
    step.what = PrimitiveStep::What::Call;
    step.object = values_.held(object.get()).bits;
    step.method = values_.held(method.get()).bits;
    step.hint = hint;
    return answered(step);
}

SymBool PrimitiveWorld::isCallable(SymValue v) {
    BVContext& c = values_.context();
    values_.held(v);
    if (!v.isObject()) return values_.truth(c.make_const(0, 1));
    return values_.truth(c.make_uf("callable", {v.bits}, 1));
}

// ToPrimitive(input [, preferredType]), a line for each step.
SymValue PrimitiveWorld::standardToPrimitive(SymValue input, Hint preferred) {
    using Type = OperatorWorld::Type;
    Slot object{input};
    // 1. If input is an Object, then
    if (values_.typeOf(input) == Type::Object) {
        // a. Let exoticToPrim be ? GetMethod(input, %Symbol.toPrimitive%).
        //    7.3.10: ? GetV; undefined for undefined or null; a TypeError for
        //    what is not callable.
        Slot exotic{read(object, PrimitiveMethod::ToPrimitive)};
        const Type type = values_.typeOf(exotic.get());
        const bool absent = type == Type::Undefined || type == Type::Null;
        if (!absent && !isCallable(exotic.get())) throw OperatorWorld::Raised{};
        // b. If exoticToPrim is not undefined, then
        if (!absent) {
            // i-iii. The hint is "default", "string" or "number".
            // iv. Let result be ? Call(exoticToPrim, input, « hint »).
            const SymValue result = call(exotic, object, preferred);
            // v. If result is not an Object, return result.
            if (values_.typeOf(result) != Type::Object) return result;
            // vi. Throw a TypeError exception.
            throw OperatorWorld::Raised{};
        }
        // c. If preferredType is not present, let preferredType be number.
        // d. Return ? OrdinaryToPrimitive(input, preferredType).
        return standardOrdinary(object.get(), preferred == Hint::String);
    }
    // 2. Return input.
    return input;
}

// OrdinaryToPrimitive(O, hint).
SymValue PrimitiveWorld::standardOrdinary(SymValue input, bool string) {
    Slot object{input};
    // 1. If hint is string, let methodNames be « "toString", "valueOf" ».
    // 2. Else, let methodNames be « "valueOf", "toString" ».
    std::vector<PrimitiveMethod> names = {PrimitiveMethod::ValueOf, PrimitiveMethod::ToString};
    if (string) names = {PrimitiveMethod::ToString, PrimitiveMethod::ValueOf};
    // 3. For each element name of methodNames, do
    for (const PrimitiveMethod name : names) {
        // a. Let method be ? Get(O, name).
        Slot method{read(object, name)};
        // b. If IsCallable(method) is true, then
        if (isCallable(method.get())) {
            // i. Let result be ? Call(method, O).
            const SymValue result = call(method, object);
            // ii. If result is not an Object, return result.
            if (values_.typeOf(result) != OperatorWorld::Type::Object) return result;
        }
    }
    // 4. Throw a TypeError exception.
    throw OperatorWorld::Raised{};
}

namespace {

void proveOne(const PrimitiveBody& body, const PrimitiveBody& standard, bool raw, size_t shape, ToPrimitiveHint hint,
              OperatorProof& proof) {
    BVContext ctx(raw);
    Node given = 0;
    const Node input = OperatorWorld::ofShape(ctx, shape, "input", given);
    PathExplorer explorer(ctx, given);
    const auto fail = [&](const std::string& what) {
        static constexpr const char* kHints[] = {"no hint", "hint number", "hint string"};
        if (proof.failure.empty()) {
            proof.failure = what + " (" + OperatorWorld::shapeName(shape) + ", " + kHints[static_cast<size_t>(hint)] + ")";
        }
    };
    struct Outcome {
        std::optional<SymValue> answer;
        OperatorWorld::Error error{};
    };
    const auto run = [&](const PrimitiveBody& of, PrimitiveWorld& w) -> Outcome {
        try {
            return {w.values().held(of(w, w.values().value(input), hint)), {}};
        } catch (const OperatorWorld::Raised& e) {
            return {std::nullopt, e.error};
        }
    };
    const bool all = explorer.explore([&] {
        try {
            PrimitiveWorld ours(explorer);
            PrimitiveWorld standards(explorer);
            ours.values().watchRoots();
            const Outcome got = run(body, ours);
            const Outcome want = run(standard, standards);
            // What a step throws is known by which it was: the last one made.
            if (ours.steps() != standards.steps()) {
                fail("reads or calls something else than the standard's");
            } else if (got.answer.has_value() != want.answer.has_value() || (!got.answer && got.error != want.error)) {
                fail("raises, or does not, other than the standard's");
            } else if (got.answer && !ours.values().sameBits(*got.answer, *want.answer)) {
                fail("answers something else than the standard's");
            }
        } catch (const PathExplorer::PathFailure& e) {
            fail(e.what());
        }
    });
    if (!all) fail("too many paths");
    proof.add(explorer.stats());
}

}  // namespace

OperatorProof proveToPrimitive(const PrimitiveBody& body, const PrimitiveBody& standard, bool raw) {
    OperatorProof proof;
    for (const ToPrimitiveHint hint : {ToPrimitiveHint::Default, ToPrimitiveHint::Number, ToPrimitiveHint::String}) {
        for (size_t shape = 0; shape < OperatorWorld::kShapes && proof.failure.empty(); ++shape) {
            proveOne(body, standard, raw, shape, hint, proof);
        }
    }
    proof.proven = proof.failure.empty();
    return proof;
}

}  // namespace bronze::check
