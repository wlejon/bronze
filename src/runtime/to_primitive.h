#pragma once

namespace bronze::runtime {

// ECMA-262 7.1.1 ToPrimitive's hint. Default and Number ask `valueOf` before
// `toString` and String asks the other way round, and a method of the program's
// own is told which it was: `'' + {}` is Default (13.15.3 asks for no hint)
// where `String({})` is String.
enum class ToPrimitiveHint { Default, Number, String };

// The properties the algorithm reads.
enum class PrimitiveMethod { ToPrimitive, ValueOf, ToString };

// 7.1.1 and 7.1.1.1, as templates over the world they run in, so one source is
// both what every conversion runs (rt_convert.cpp, over Value and Rooted) and
// what is proven equal to the standard's steps (check/prove_to_primitive.h,
// over symbolic values).
//
// A World has Value, a Slot (a rooted Value: made from one, and get) and
//     read(object, m)              7.3.2 Get of a PrimitiveMethod
//     isCallable(v)                7.2.3, which a Proxy of a function is too
//     call(method, object)         7.3.13 with the object as `this`
//     call(method, object, hint)   and one argument, the hint's name
//     refuseMethod(), refuseObject()
//                                  raise a TypeError: @@toPrimitive is not a
//                                  function; no method gave a primitive
// Reading and calling run the program's own code: they may throw, and may move
// everything no Slot holds.

// 7.1.1.1 OrdinaryToPrimitive, on its own for the ONE caller that must skip the
// @@toPrimitive below: `Date.prototype[Symbol.toPrimitive]` (21.4.4.45) is
// defined as a call of this, and would find itself.
template <class World>
typename World::Value ordinaryToPrimitive(World& w, typename World::Slot& input, ToPrimitiveHint hint) {
    const bool textFirst = hint == ToPrimitiveHint::String;
    for (const PrimitiveMethod name : {textFirst ? PrimitiveMethod::ToString : PrimitiveMethod::ValueOf,
                                       textFirst ? PrimitiveMethod::ValueOf : PrimitiveMethod::ToString}) {
        // An ordinary read, so the method is whatever the receiver's chain
        // answers. One that is not callable is SKIPPED, and is no error:
        // `{ toString: 1 }` falls through to `valueOf`.
        typename World::Slot method{w.read(input, name)};
        if (!w.isCallable(method.get())) continue;
        const typename World::Value result = w.call(method, input);
        if (!result.isObject()) return result;
    }
    w.refuseObject();
}

// 7.1.1. A primitive is its own answer. An object that has `Symbol.toPrimitive`
// never has `valueOf` or `toString` read at all.
template <class World>
typename World::Value toPrimitive(World& w, typename World::Slot& input, ToPrimitiveHint hint) {
    if (!input.get().isObject()) return input.get();
    {
        typename World::Slot exotic{w.read(input, PrimitiveMethod::ToPrimitive)};
        const typename World::Value method = exotic.get();
        if (!method.isUndefined() && !method.isNull()) {
            if (!w.isCallable(method)) w.refuseMethod();
            const typename World::Value result = w.call(exotic, input, hint);
            if (result.isObject()) w.refuseObject();
            return result;
        }
    }
    return ordinaryToPrimitive(w, input, hint);
}

}  // namespace bronze::runtime
