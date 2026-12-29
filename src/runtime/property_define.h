#pragma once

#include "runtime/property_write.h"

namespace bronze::runtime {

// Defining a property of an ordinary object (`{x: v}`, a class field,
// `Object.defineProperty`: ECMA-262 10.1.6.3): what the object may refuse, and
// what the property is afterwards. A template over the world it runs in, as
// property_write.h's are, and proven the same way (check/prove_property_define.h).
//
// A Desc says which fields the descriptor has and what the attributes among
// them are: hasValue, hasWritable, hasEnumerable, hasConfigurable, hasGet,
// hasSet; wantWritable, wantEnumerable, wantConfigurable. Its value and
// functions the world knows.
//
// Beside what property_write.h asks, a World has
//     Own::enumerable, Own::configurable
//     sameValue(object, slot), sameGetter(object, slot), sameSetter(object, slot)
//                                  is that what the descriptor has?
// and the ends:
//     addValue(object, writable, enumerable, configurable)
//     addPair(object, enumerable, configurable)
//                                  a new property, `undefined` where the
//                                  descriptor has nothing
//     store(object, slot)          the value is the property's now
//     storePair(object, slot)      the functions the descriptor has are
//     leaveAsIs(object)
//     becomeValue(object, own, kept, writable, enumerable, configurable)
//     becomePair(object, own, kept, enumerable, configurable)
//                                  other attributes, or another kind; where the
//                                  descriptor has nothing, what the property
//                                  held (`kept`) or `undefined`
//     refuseClosed(object), refuseChange(object)
// and is told, before a store of a value,
//     foundValue(object, own)

// May a property that is not configurable be given this descriptor?
template <class World, class Desc>
bool fixedTakes(World& w, typename World::Object object, const typename World::Own& own, const Desc& d) {
    if (d.hasConfigurable && d.wantConfigurable) return false;
    if (d.hasEnumerable && d.wantEnumerable != own.enumerable) return false;
    if (own.accessor) {
        if (d.hasValue || d.hasWritable) return false;
        if (d.hasGet && !w.sameGetter(object, own.slot)) return false;
        return !d.hasSet || w.sameSetter(object, own.slot);
    }
    if (d.hasGet || d.hasSet) return false;
    if (own.writable) return true;
    if (d.hasWritable && d.wantWritable) return false;
    return !d.hasValue || w.sameValue(object, own.slot);
}

template <class World, class Desc>
typename World::Done defineProperty(World& w, typename World::Object object, const Desc& d) {
    const bool pair = d.hasGet || d.hasSet;
    const typename World::Shape shape = w.shapeOf(object);
    typename World::Own own;
    if (!w.hasShape(shape) || !w.own(shape, own)) {
        if (!w.extensible(shape)) return w.refuseClosed(object);
        const bool enumerable = d.hasEnumerable && d.wantEnumerable;
        const bool configurable = d.hasConfigurable && d.wantConfigurable;
        if (pair) return w.addPair(object, enumerable, configurable);
        return w.addValue(object, d.hasWritable && d.wantWritable, enumerable, configurable);
    }
    if (!own.configurable && !fixedTakes(w, object, own, d)) return w.refuseChange(object);
    // A descriptor of attributes alone changes no value to an accessor or back.
    const bool accessor = pair || (own.accessor && !d.hasValue && !d.hasWritable);
    const bool kept = accessor == own.accessor;
    const bool enumerable = d.hasEnumerable ? d.wantEnumerable : own.enumerable;
    const bool configurable = d.hasConfigurable ? d.wantConfigurable : own.configurable;
    const bool alike = kept && enumerable == own.enumerable && configurable == own.configurable;
    if (accessor) {
        if (!alike) return w.becomePair(object, own, kept, enumerable, configurable);
        return pair ? w.storePair(object, own.slot) : w.leaveAsIs(object);
    }
    const bool writable = d.hasWritable ? d.wantWritable : kept && own.writable;
    if (!alike || writable != own.writable) {
        return w.becomeValue(object, own, kept, writable, enumerable, configurable);
    }
    // One that can never change has this value already.
    if (!d.hasValue || (!own.writable && !own.configurable)) return w.leaveAsIs(object);
    w.foundValue(object, own);
    return w.store(object, own.slot);
}

// May the site of a literal or a field, which gives a property its value and
// every attribute, leave an entry for the property it stored to? The entry says
// where the value goes, so only for one that has the attributes already.
template <class World>
bool definedIsCacheable(World& w, typename World::Object object, const typename World::Own& own) {
    return !own.accessor && own.writable && own.enumerable && own.configurable && storeIsCacheable(w, object);
}

}  // namespace bronze::runtime
