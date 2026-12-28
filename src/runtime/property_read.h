#pragma once

#include <cstdint>

#include "abi/bronze_abi_layout.h"

namespace bronze::runtime {

// Reading a named property up a chain of ordinary objects (ECMA-262 10.1.8.1),
// and the inline-cache entries that answer the same read without the walk.
//
// Templates over the world they run in, so one source is both what every read
// runs (object.cpp, over ObjectHeader and Shape) and what is proven equal to
// the standard's steps (check/prove_property_read.h, over symbolic objects):
// the walk gives the standard's answer, and an entry it leaves behind, met
// later by any object whatever has happened in between, does too or is
// refused.
//
// A World has Object, Shape, Value, SlotNumber, Own (what a shape says of the key:
// whether it is an `accessor`, and its `slot`) and
//     depthLimit()                 links a walk may take before it gives up
//     shapeOf(object)              its shape; hasShape(shape): it has one
//     own(shape, Own&)             does the shape hold the key?
//     slotValue(object, slot)
//     prototype(shape)             a Value; isObject(value)
//     linkIsProxy(value), linkIsExotic(value)
//                                  members its shape does not hold
//     linkHasShape(value)          its shape is all there is of it otherwise
//     asObject(value)
//     hazard()                     an exotic link that carries a shape may be
//                                  on some chain
//     isUndefined(value), undefined()

// The words of an entry's depth.
constexpr bool entryIsAccessor(uint32_t depth) noexcept { return (depth & BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG) != 0; }
constexpr bool entryIsAbsent(uint32_t depth) noexcept { return (depth & BRONZE_ABI_IC_DEPTH_ABSENT_FLAG) != 0; }
constexpr bool entryIsStatics(uint32_t depth) noexcept { return (depth & BRONZE_ABI_IC_DEPTH_STATICS_FLAG) != 0; }
constexpr uint32_t entryLinks(uint32_t depth) noexcept {
    return depth & ~(BRONZE_ABI_IC_DEPTH_ACCESSOR_FLAG | BRONZE_ABI_IC_DEPTH_ABSENT_FLAG |
                     BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG | BRONZE_ABI_IC_DEPTH_OBJECT_FLAG);
}

// Is the entry still about the chain it was filled against, for a receiver at
// `shape`: a property found, and one found nowhere. `epoch` gives the prototype
// epoch, asked only of an entry that speaks of more than the receiver.
template <class Entry, class Shape, class Epoch>
bool entryDescribes(const Entry& e, Shape shape, Epoch&& epoch) {
    return e.isRealShape() && !entryIsAbsent(e.cached_depth) && !entryIsStatics(e.cached_depth) &&
           e.cached_shape == shape && (entryLinks(e.cached_depth) == 0 || e.cached_epoch == epoch());
}
template <class Entry, class Shape, class Epoch>
bool entryDescribesAbsent(const Entry& e, Shape shape, Epoch&& epoch) {
    return e.isRealShape() && entryIsAbsent(e.cached_depth) && e.cached_shape == shape && e.cached_epoch == epoch();
}

// The object `depth` links up from `start`, if an entry may walk there:
// every link one whose shape is the whole of it and whose every change the
// prototype epoch tells. `refused` when a link was not, rather than missing.
template <class World>
bool holderThroughLinks(World& w, typename World::Object start, uint32_t depth, typename World::Object& holder,
                        bool& refused) {
    refused = false;
    const bool hazard = w.hazard();
    typename World::Object cur = start;
    for (uint32_t i = 0; i < depth; ++i) {
        const typename World::Shape shape = w.shapeOf(cur);
        if (!w.hasShape(shape)) return false;
        const typename World::Value proto = w.prototype(shape);
        if (!w.isObject(proto) || !w.linkHasShape(proto)) return false;
        if (hazard && w.linkIsExotic(proto)) return false;
        cur = w.asObject(proto);
        const typename World::Shape link = w.shapeOf(cur);
        if (w.hasShape(link) && !w.linkCacheable(link)) {
            refused = true;
            return false;
        }
    }
    holder = cur;
    return true;
}

// Does the chain above `start` end, with every link up to there one an entry
// may speak for? What saying "found nowhere" takes. A dictionary nothing can be
// added to needs no mark: the mark is what makes an add move the epoch.
template <class World>
bool chainEndsCacheable(World& w, typename World::Object start) {
    const bool hazard = w.hazard();
    typename World::Object cur = start;
    for (uint32_t depth = 0; depth <= w.depthLimit(); ++depth) {
        const typename World::Value proto = w.prototype(w.shapeOf(cur));
        if (!w.isObject(proto)) return true;
        if (!w.linkHasShape(proto)) return false;
        if (hazard && w.linkIsExotic(proto)) return false;
        cur = w.asObject(proto);
        const typename World::Shape shape = w.shapeOf(cur);
        if (!w.hasShape(shape) || !w.closedOrShaped(shape)) return false;
        if (!w.marked(shape) && !w.isDictionary(shape)) return false;
    }
    return false;  // a cycle, or a chain past the bound: not an answer
}

// The rest of a read whose holder is known: a slot's value, or what its getter
// gives (10.1.8.1 steps 4 to 7).
template <class World>
typename World::Value answerFrom(World& w, typename World::Object holder, typename World::SlotNumber slot, bool accessor) {
    const typename World::Value held = w.slotValue(holder, slot);
    if (!accessor || w.isUndefined(held)) return held;
    return w.callGetter(held);
}

// The read a found entry answers for `receiver`. False: it does not, and the
// walk is to be made.
template <class World, class Entry>
bool readThroughEntry(World& w, typename World::Object receiver, const Entry& e, typename World::Value& out) {
    const auto epoch = [&w] { return w.epoch(); };
    const typename World::Shape shape = w.shapeOf(receiver);
    if (entryDescribesAbsent(e, shape, epoch)) {
        out = w.undefined();
        return true;
    }
    if (!entryDescribes(e, shape, epoch)) return false;
    typename World::Object holder = receiver;
    if (const uint32_t links = entryLinks(e.cached_depth); links != 0) {
        bool refused = false;
        if (!holderThroughLinks(w, receiver, links, holder, refused)) return false;
    }
    out = answerFrom(w, holder, e.cached_slot, entryIsAccessor(e.cached_depth));
    return true;
}

// 10.1.8.1 OrdinaryGet from `start`, whose shape is the whole of it. Besides,
// the World is told
//     found(start, holder, depth, own)   where the property was, before it is read
//     nowhere(start)                     that no link has it: what the read gives
//     rest(link)                         to do the rest of the read at a link
//                                        with a [[Get]] of its own
//     tooDeep()
template <class World>
typename World::Value readUpChain(World& w, typename World::Object start) {
    typename World::Object holder = start;
    for (uint32_t depth = 0; depth <= w.depthLimit(); ++depth) {
        const typename World::Shape shape = w.shapeOf(holder);
        if (!w.hasShape(shape)) return w.undefined();
        typename World::Own own;
        if (w.own(shape, own)) {
            w.found(start, holder, depth, own);
            return answerFrom(w, holder, own.slot, own.accessor);
        }
        const typename World::Value proto = w.prototype(shape);
        if (!w.isObject(proto)) return w.nowhere(start);
        if (w.linkIsProxy(proto) || w.linkIsExotic(proto)) return w.rest(proto);
        holder = w.asObject(proto);
    }
    w.tooDeep();
}

// May the walk that found the property at `holder`, `depth` links above
// `start`, leave an entry saying so?
template <class World>
bool foundIsCacheable(World& w, typename World::Object start, typename World::Object holder, uint32_t depth) {
    if (!w.receiverCacheable(w.shapeOf(start))) return false;
    if (depth == 0) return true;
    typename World::Object through = start;
    bool refused = false;
    return holderThroughLinks(w, start, depth, through, refused) && w.sameObject(through, holder);
}

// And the one that found it nowhere?
template <class World>
bool nowhereIsCacheable(World& w, typename World::Object start) {
    return w.receiverCacheable(w.shapeOf(start)) && chainEndsCacheable(w, start);
}

}  // namespace bronze::runtime
