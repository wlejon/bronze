#pragma once

#include "runtime/dictionary.h"
#include "runtime/fn.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/shape_upkeep.h"

namespace bronze::runtime {

// An object of the heap that is about to change (shape_upkeep.h). Nothing here
// allocates on the heap, so the object stays where it is.
struct HeapUpkeep {
    using Shape = bronze::Shape*;
    ObjectHeader* object;

    Shape shape() const noexcept { return object->shape; }
    bool isTable(Shape s) const noexcept { return s->isDictionary(); }
    bool settled(Shape s) const noexcept { return s->dict->shared || s->dict->level != IntegrityLevel::Open; }
    bool readCached(Shape s) const noexcept { return s->dict->was_read_cached; }
    bool marked(Shape s) const noexcept { return s->used_as_prototype; }
    bool holdsFunction(uint32_t slot) const noexcept {
        const Value held = object->getSlot(slot);
        return held.isObject() && held.asObject<HeapObjectHeader>()->flags == HeapKind::Function;
    }

    void moveEpoch() const {
        bumpProtoMutationEpoch();
        rtNoteGlobalShapeChange(object->shape);
    }
    void makeTable() const {
        Rooted<Value> self{Value::fromObject(object)};
        ObjectHeader::toDictionary(rtArena(), self);
    }
    void copyTable() const {
        Rooted<Value> self{Value::fromObject(object)};
        ObjectHeader::reshapeDictionary(self);
    }
    void freshShape() const { ObjectHeader::detachCachedDictShape(object); }
    void retireAnswers() const { object->shape->dict->retireAnswers(); }
    void mark() const { object->shape->used_as_prototype = true; }
    void makeMarkedNodes() const { bronze::Shape::moveToMarkedNodes(rtArena(), object); }
};

inline void rtReadyTable(ObjectHeader* object, TableChange change) {
    HeapUpkeep world{object};
    readyTable(world, change);
}

}  // namespace bronze::runtime
