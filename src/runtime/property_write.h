#pragma once

#include "runtime/property_read.h"

namespace bronze::runtime {

// Writing a named property of an ordinary object (`o.x = v`: ECMA-262
// 10.1.9.1, the receiver being the object), and the inline-cache entries that
// do the same without the walk. Templates over the world they run in, as
// property_read.h's are, and proven the same way (check/prove_property_write.h).
//
// Beside what property_read.h asks, a World has Done, what a write ends in, and
//     Own::writable
//     setterValue(object, slot)    of an accessor at `slot`
//     extensible(shape)
//     overridable(shape, own)      this read-only name of it does not stand in the way of
//                                  a write to an object below (lockdown.h)
// and the ends:
//     store(object, slot)          the value is the property's now
//     add(object)                  the object has the property, plain, with the value
//     addAs(object, next, slot)    the same, `next` its shape after
//     callSetter(setter)           with the value, on the receiver
//     refuseReadOnly(object, own), refuseNoSetter(), refuseClosed(object)
//     restOfWrite(link)            the link's own [[Set]] does the rest
// and is told, before the write is made,
//     foundOwn(start, own)         the receiver has it, writable
//     foundSetter(start, holder, depth, own)

// What the setter `holder` has at `slot` makes of the write.
template <class World>
typename World::Done writeBySetter(World& w, typename World::Object holder, typename World::SlotNumber slot) {
    const typename World::Value setter = w.setterValue(holder, slot);
    if (w.isUndefined(setter)) return w.refuseNoSetter();
    return w.callSetter(setter);
}

template <class World>
typename World::Done writeUpChain(World& w, typename World::Object start) {
    const typename World::Shape shape = w.shapeOf(start);
    typename World::Own own;
    if (w.own(shape, own)) {
        if (own.accessor) {
            w.foundSetter(start, start, 0, own);
            return writeBySetter(w, start, own.slot);
        }
        if (!own.writable) return w.refuseReadOnly(start, own);
        w.foundOwn(start, own);
        return w.store(start, own.slot);
    }
    // The nearest link with the name says whether it may be written at all; a
    // plain one is shadowed.
    typename World::Object holder = start;
    for (uint32_t depth = 1; depth <= w.depthLimit() + 1; ++depth) {
        const typename World::Shape at = w.shapeOf(holder);
        if (!w.hasShape(at)) break;
        const typename World::Value proto = w.prototype(at);
        if (!w.isObject(proto)) break;
        if (w.linkIsProxy(proto) || w.linkIsExotic(proto)) return w.restOfWrite(proto);
        if (depth > w.depthLimit()) w.tooDeep();
        holder = w.asObject(proto);
        const typename World::Shape link = w.shapeOf(holder);
        if (!w.hasShape(link) || !w.own(link, own)) continue;
        if (own.accessor) {
            w.foundSetter(start, holder, depth, own);
            return writeBySetter(w, holder, own.slot);
        }
        if (!own.writable && !w.overridable(link, own)) return w.refuseReadOnly(holder, own);
        break;
    }
    if (!w.extensible(shape)) return w.refuseClosed(start);
    return w.add(start);
}

// The same write where the object written to, `receiver`, is not the one the
// walk starts at (`super.x = v`, `Reflect.set`): what `start` or a link above
// it has decides whether there is a store at all, and then what the receiver
// has itself, whose own chain nobody asks.
template <class World>
typename World::Done writeUpChainOnto(World& w, typename World::Object start, typename World::Object receiver) {
    typename World::Own own;
    typename World::Object holder = start;
    for (uint32_t depth = 0;; ++depth) {
        const typename World::Shape at = w.shapeOf(holder);
        if (!w.hasShape(at)) break;
        if (w.own(at, own)) {
            if (own.accessor) return writeBySetter(w, holder, own.slot);
            if (!own.writable && !w.overridable(at, own)) return w.refuseReadOnly(holder, own);
            break;
        }
        const typename World::Value proto = w.prototype(at);
        if (!w.isObject(proto)) break;
        if (w.linkIsProxy(proto) || w.linkIsExotic(proto)) return w.restOfWrite(proto);
        if (depth >= w.depthLimit()) w.tooDeep();
        holder = w.asObject(proto);
    }
    const typename World::Shape shape = w.shapeOf(receiver);
    if (w.own(shape, own)) {
        if (own.accessor) return w.refuseNoSetter();
        if (!own.writable) return w.refuseReadOnly(receiver, own);
        return w.store(receiver, own.slot);
    }
    if (!w.extensible(shape)) return w.refuseClosed(receiver);
    return w.add(receiver);
}

// May the write that found the receiver's own property leave an entry? Not for
// a prototype's: a store by its entry would replace a method unseen.
template <class World>
bool storeIsCacheable(World& w, typename World::Object start) {
    const typename World::Shape shape = w.shapeOf(start);
    return w.storeCacheable(shape) && !w.marked(shape);
}

// And the one that found an accessor at `holder`, `depth` links up?
template <class World>
bool setterIsCacheable(World& w, typename World::Object start, typename World::Object holder, uint32_t depth) {
    if (w.isDictionary(w.shapeOf(start))) return false;
    if (depth == 0) return true;
    typename World::Object through = start;
    bool refused = false;
    return holderThroughLinks(w, start, depth, through, refused) && w.sameObject(through, holder);
}

// Does the entry name the shape an object at `shape` has once it is given this
// property: one node above, the node this property's, a plain one? The epoch
// says that nothing on the chain has come to stand in the way since a walk
// found nothing there; it is a store's entry's too, but no epoch ever is that.
template <class World, class Entry>
bool entryAdds(World& w, const Entry& e, typename World::Shape shape) {
    if (!e.isRealShape() || entryIsAccessor(e.cached_depth) || entryIsAbsent(e.cached_depth) ||
        entryLinks(e.cached_depth) != 0) {
        return false;
    }
    if (!w.hasShape(shape) || w.isDictionary(shape)) return false;
    return w.isPlainAddOf(e.cached_shape, shape, e.cached_slot) && e.cached_epoch == w.epoch();
}

// The write an entry does for `receiver`. False: none, and nothing is done.
template <class World, class Entry>
bool writeThroughEntry(World& w, typename World::Object receiver, const Entry& e, typename World::Done& done) {
    const auto epoch = [&w] { return w.epoch(); };
    const typename World::Shape shape = w.shapeOf(receiver);
    if (entryDescribes(e, shape, epoch)) {
        const uint32_t links = entryLinks(e.cached_depth);
        if (!entryIsAccessor(e.cached_depth)) {
            if (links != 0) return false;
            done = w.store(receiver, e.cached_slot);
            return true;
        }
        typename World::Object holder = receiver;
        bool refused = false;
        if (links != 0 && !holderThroughLinks(w, receiver, links, holder, refused)) return false;
        done = writeBySetter(w, holder, e.cached_slot);
        return true;
    }
    if (!entryAdds(w, e, shape)) return false;
    done = w.addAs(receiver, e.cached_shape, e.cached_slot);
    return true;
}

}  // namespace bronze::runtime
