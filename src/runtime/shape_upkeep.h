#pragma once

// WHAT A CHANGE TO AN OBJECT OWES THE CACHES.
//
// An inline cache entry names a shape and trusts it. What it trusts:
//
//   - a node of the transition tree, or a table that is sealed or frozen, says
//     the same for good;
//   - a table a read's entry names says the same while an object is at it
//     (Dictionary::was_read_cached);
//   - an object that is somebody's prototype has a MARKED shape
//     (Shape::used_as_prototype), and while the prototype epoch stands, its
//     shape says the same and the functions in its slots are the same;
//   - a store's entry never names a marked shape.
//
// Every change goes through one of the functions below first, over the heap
// (HeapUpkeep, runtime/upkeep_world.h) and in the proof that they keep all of
// this (check/prove_shape_upkeep.h). The World holds the object that changes.

#include <cstdint>

namespace bronze::runtime {

enum class TableChange : uint8_t {
    Add,         // a name the object does not have
    Remove,      // a name goes
    Move,        // a name goes from a value to an accessor, or back
    Refuse,      // a name stops being writable
    Attributes,  // nothing a cache speaks of: enumerable, configurable
};

// The object gets a table of its own that `change` may then be made to.
template <class World>
void readyTable(World& w, TableChange change) {
    const auto shape = w.shape();
    if (change != TableChange::Attributes && w.marked(shape)) w.moveEpoch();
    if (!w.isTable(shape)) {
        w.makeTable();
    } else if (w.settled(shape)) {
        // Shared with other objects, or trusted for good.
        w.copyTable();
    } else if (change != TableChange::Refuse && change != TableChange::Attributes && w.readCached(shape)) {
        w.freshShape();
    }
    if (change == TableChange::Remove || change == TableChange::Move) w.retireAnswers();
}

// The object's prototype is about to be another.
template <class World>
void readyPrototypeChange(World& w) {
    w.moveEpoch();
    const auto shape = w.shape();
    if (!w.isTable(shape)) w.makeTable();
    else if (w.settled(shape)) w.copyTable();
    else if (w.readCached(shape)) w.freshShape();
}

// The object is about to be somebody's prototype.
template <class World>
void becomePrototype(World& w) {
    const auto shape = w.shape();
    if (w.marked(shape)) return;
    if (!w.isTable(shape)) {
        // A store's entry may name the nodes it is at: it moves to copies.
        w.makeMarkedNodes();
        return;
    }
    // Nor is the shape that sealed or frozen objects of one layout share its own.
    if (w.settled(shape)) w.copyTable();
    w.mark();
}

// The object is about to take an edge of the transition tree.
template <class World>
void readyNodeAdd(World& w) {
    if (w.marked(w.shape())) w.moveEpoch();
}

// Its own slot is about to hold another value.
template <class World, class Slot>
void readyOverwrite(World& w, Slot slot) {
    if (w.marked(w.shape()) && w.holdsFunction(slot)) w.moveEpoch();
}

// May the object, sealed or frozen, take the shape all of its layout share?
template <class World>
auto maySealShared(World& w) {
    const auto shape = w.shape();
    return !w.isTable(shape) && !w.marked(shape);
}

}  // namespace bronze::runtime
