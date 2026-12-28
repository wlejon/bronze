#include <doctest/doctest.h>

#include "check/prove_to_primitive.h"

#include <string>
#include <vector>

using namespace bronze;
using check::OperatorProof;
using check::OperatorWorld;
using check::PrimitiveBody;
using check::PrimitiveWorld;
using check::SymValue;
using Hint = runtime::ToPrimitiveHint;
using Method = runtime::PrimitiveMethod;
using Slot = OperatorWorld::Slot;

namespace {

SymValue whole(PrimitiveWorld& w, SymValue v, Hint hint) {
    Slot input{v};
    return runtime::toPrimitive(w, input, hint);
}
SymValue ordinary(PrimitiveWorld& w, SymValue v, Hint hint) {
    if (!v.isObject()) return v;
    Slot input{v};
    return runtime::ordinaryToPrimitive(w, input, hint);
}
SymValue standard(PrimitiveWorld& w, SymValue v, Hint hint) { return w.standardToPrimitive(v, hint); }
SymValue standardOrdinary(PrimitiveWorld& w, SymValue v, Hint hint) {
    return v.isObject() ? w.standardOrdinary(v, hint == Hint::String) : v;
}

}  // namespace

TEST_CASE("operator proof: the runtime's ToPrimitive is the standard's") {
    for (const bool raw : {false, true}) {
        for (const auto& [name, body, steps] :
             {std::tuple<const char*, PrimitiveBody, PrimitiveBody>{"ToPrimitive", whole, standard},
              {"OrdinaryToPrimitive", ordinary, standardOrdinary}}) {
            const OperatorProof p = check::proveToPrimitive(body, steps, raw);
            MESSAGE(std::string(name) << ": " << p.stats.paths << " paths, " << p.stats.queries << " queries, "
                                      << p.stats.undecided << " undecided");
            CHECK_MESSAGE(p.proven, p.failure);
            CHECK(p.stats.undecided == 0);
            CHECK(p.stats.paths > 20);
        }
    }
}

TEST_CASE("operator proof: a wrong ToPrimitive is refuted") {
    // OrdinaryToPrimitive with a step of it done by `one`.
    const auto ordinaryBy = [](auto one) {
        return [one](PrimitiveWorld& w, SymValue v, Hint hint) {
            if (!v.isObject()) return v;
            Slot input{v};
            const bool text = hint == Hint::String;
            for (const Method m : {text ? Method::ToString : Method::ValueOf, text ? Method::ValueOf : Method::ToString}) {
                Slot method{w.read(input, m)};
                if (const std::optional<SymValue> r = one(w, input, method)) return *r;
            }
            throw OperatorWorld::Raised{};
        };
    };
    using Answer = std::optional<SymValue>;
    struct Wrong {
        const char* name;
        PrimitiveBody body;
        PrimitiveBody steps;
    };
    const std::vector<Wrong> all = {
        {"hint string asks valueOf first",
         [](PrimitiveWorld& w, SymValue v, Hint hint) {
             return ordinary(w, v, hint == Hint::String ? Hint::Number : hint);
         }, standardOrdinary},
        {"no hint is hint number",
         [](PrimitiveWorld& w, SymValue v, Hint hint) {
             return whole(w, v, hint == Hint::Default ? Hint::Number : hint);
         }, standard},
        {"no Symbol.toPrimitive", ordinary, standard},
        {"an object from Symbol.toPrimitive goes on to valueOf",
         [](PrimitiveWorld& w, SymValue v, Hint hint) {
             if (!v.isObject()) return v;
             Slot input{v};
             Slot exotic{w.read(input, Method::ToPrimitive)};
             if (!exotic.get().isUndefined() && !exotic.get().isNull()) {
                 if (!w.isCallable(exotic.get())) w.refuseMethod();
                 const SymValue r = w.call(exotic, input, hint);
                 if (!r.isObject()) return r;
             }
             return runtime::ordinaryToPrimitive(w, input, hint);
         }, standard},
        {"a null Symbol.toPrimitive is refused",
         [](PrimitiveWorld& w, SymValue v, Hint hint) {
             if (!v.isObject()) return v;
             Slot input{v};
             Slot exotic{w.read(input, Method::ToPrimitive)};
             if (exotic.get().isUndefined()) return runtime::ordinaryToPrimitive(w, input, hint);
             if (!w.isCallable(exotic.get())) w.refuseMethod();
             const SymValue r = w.call(exotic, input, hint);
             if (r.isObject()) w.refuseObject();
             return r;
         }, standard},
        {"a method that is not callable is refused",
         ordinaryBy([](PrimitiveWorld& w, Slot& input, Slot& method) -> Answer {
             if (!w.isCallable(method.get())) w.refuseMethod();
             const SymValue r = w.call(method, input);
             return r.isObject() ? Answer{} : Answer{r};
         }), standardOrdinary},
        {"only some of what is callable is called",
         ordinaryBy([](PrimitiveWorld& w, Slot& input, Slot& method) -> Answer {
             auto& c = w.values().context();
             if (!w.isCallable(method.get()) || !w.values().truth(c.make_uf("is_function", {method.get().bits}, 1))) return {};
             const SymValue r = w.call(method, input);
             return r.isObject() ? Answer{} : Answer{r};
         }), standardOrdinary},
        {"an object is an answer",
         ordinaryBy([](PrimitiveWorld& w, Slot& input, Slot& method) -> Answer {
             if (!w.isCallable(method.get())) return {};
             return w.call(method, input);
         }), standardOrdinary},
        {"the method is its own receiver",
         ordinaryBy([](PrimitiveWorld& w, Slot&, Slot& method) -> Answer {
             if (!w.isCallable(method.get())) return {};
             const SymValue r = w.call(method, method);
             return r.isObject() ? Answer{} : Answer{r};
         }), standardOrdinary},
        {"what a method throws is swallowed",
         ordinaryBy([](PrimitiveWorld& w, Slot& input, Slot& method) -> Answer {
             if (!w.isCallable(method.get())) return {};
             try {
                 const SymValue r = w.call(method, input);
                 return r.isObject() ? Answer{} : Answer{r};
             } catch (const OperatorWorld::Raised&) {
                 return {};
             }
         }), standardOrdinary},
        {"the object is held across its own method",
         [](PrimitiveWorld& w, SymValue v, Hint hint) {
             if (!v.isObject()) return v;
             {
                 Slot input{v};
                 w.read(input, Method::ToPrimitive);
             }
             Slot again{v};
             return runtime::ordinaryToPrimitive(w, again, hint);
         }, standard},
    };
    for (const Wrong& one : all) {
        const OperatorProof p = check::proveToPrimitive(one.body, one.steps);
        MESSAGE(std::string(one.name) << ": " << p.failure);
        CHECK_FALSE(p.proven);
        CHECK_FALSE(p.failure.empty());
    }
}
