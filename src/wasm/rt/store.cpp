#include "wasm/rt/store.h"

#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/integrity.h"
#include "runtime/native_handle.h"
#include "runtime/rt_state.h"

#include <memory>

namespace bronze::wasm {

namespace {

constexpr uint64_t kCleared = kUndefinedBits;

// Marks the handles that stand for cells. A class tag's low bits are the
// handle's own.
alignas(8) const char kCellObjectClass = 0;

thread_local Store* t_store = nullptr;
thread_local bool t_ended = false;

// Frees the store when its thread ends. The heap may outlive it: its finalizers
// and its tracer source then find no store.
struct StoreOwner {
    Store* store = nullptr;
    ~StoreOwner() {
        Store* ending = store;
        store = nullptr;
        t_store = nullptr;
        t_ended = true;
        delete ending;
    }
};
thread_local StoreOwner t_owner;

}  // namespace

// A young collection: anchors are old, so only the JS values matter, and an
// entity it cannot decide about keeps all of its own.
class Store::Strong final : public EdgeVisitor {
public:
    explicit Strong(brass::gc::Tracer& tracer) : tracer_(tracer) {}
    void value(uint64_t* slot) override { tracer_.visit(slot); }
    void entity(const Entity*) override {}
    void wrapper(uint64_t* slot) override { tracer_.visit(slot); }

private:
    brass::gc::Tracer& tracer_;
};

// A full collection: what an entity holds lives as long as its anchor does.
class Store::Ephemerons final : public EdgeVisitor {
public:
    explicit Ephemerons(std::vector<Edge>& edges) : edges_(edges) {}
    void from(uint64_t anchor) {
        anchor_ = anchor;
        last_ = nullptr;
    }
    void value(uint64_t* slot) override { edges_.push_back({anchor_, 0, slot}); }
    void entity(const Entity* held) override {
        // A table's run of one module's functions is one edge.
        if (!held || held == last_) return;
        last_ = held;
        edges_.push_back({anchor_, held->anchor_, nullptr});
    }
    void wrapper(uint64_t* slot) override {
        if (*slot == kCleared) return;
        edges_.push_back({anchor_, 0, slot});
        edges_.push_back({*slot, anchor_, nullptr});
    }

private:
    std::vector<Edge>& edges_;
    uint64_t anchor_ = kCleared;
    const Entity* last_ = nullptr;
};

Store::Store() { traps_.fill(kCleared); }

Store::~Store() {
    for (Entity* entity : entities_) delete entity;
    for (ExceptionData* exception : exceptions_) delete exception;
    for (CellObject* object : cellObjects_) delete object;
}

Store* Store::existing() { return t_store; }

Store& Store::current() {
    if (t_store) return *t_store;
    if (t_ended) runtime::rtThrowError(runtime::ErrorKind::Error, "WebAssembly used on an ending thread");
    t_owner.store = new Store();
    t_store = t_owner.store;
    runtime::rtHeap().add_tracer_source([](brass::gc::Tracer& tracer) {
        if (t_store) t_store->trace(tracer);
    });
    return *t_store;
}

void Store::adoptEntity(Entity* entity) {
    std::unique_ptr<Entity, void (*)(Entity*)> owned(entity, [](Entity* e) { delete e; });
    entities_.reserve(entities_.size() + 1);
    HeapObjectHeader* cell = runtime::rtHeap().allocateOld(sizeof(uint64_t), bronze::Tag::Object);
    cell->flags = HeapKind::ValueBlock;
    *cell->payload<uint64_t>() = kUndefinedBits;
    runtime::rtRegisterHeapFinalizer(cell, entity, &Store::destroyEntity, runtime::Finalize::InSweep);
    entity->anchor_ = Value::fromObject(cell).rawBits();
    entity->position_ = static_cast<uint32_t>(entities_.size());
    entities_.push_back(owned.release());
}

// Inside a sweep: other entities may be dead or gone already, so a destructor
// follows no pointer to one.
void Store::destroyEntity(void* data) {
    Store* store = t_store;
    if (!store) return;  // the thread's store freed it
    auto* entity = static_cast<Entity*>(data);
    std::vector<Entity*>& all = store->entities_;
    all[entity->position_] = all.back();
    all[entity->position_]->position_ = entity->position_;
    all.pop_back();
    delete entity;
}

void Store::destroyException(void* data) {
    Store* store = t_store;
    if (!store) return;
    auto* exception = static_cast<ExceptionData*>(data);
    std::vector<ExceptionData*>& all = store->exceptions_;
    all[exception->position] = all.back();
    all[exception->position]->position = exception->position;
    all.pop_back();
    delete exception;
}

void Store::destroyCellObject(void* data) {
    Store* store = t_store;
    if (!store) return;
    auto* object = static_cast<CellObject*>(data);
    std::vector<CellObject*>& all = store->cellObjects_;
    all[object->position] = all.back();
    all[object->position]->position = object->position;
    all.pop_back();
    store->objectsStale_ = true;
    delete object;
}

Value Store::objectForCell(Value cell) {
    const uint64_t epoch = runtime::rtHeap().relocation_epoch();
    if (objectsStale_ || epoch != objectsEpoch_) {
        objectByCell_.clear();
        for (CellObject* made : cellObjects_) {
            if (made->object != kCleared) objectByCell_.emplace(made->cell, made);
        }
        objectsStale_ = false;
        objectsEpoch_ = epoch;
    }
    const auto found = objectByCell_.find(cell.rawBits());
    if (found != objectByCell_.end() && found->second->object != kCleared) return Value(found->second->object);

    ShadowStackFrame frame;
    Rooted<Value> kept{cell};
    auto made = std::make_unique<CellObject>();
    cellObjects_.reserve(cellObjects_.size() + 1);
    Rooted<Value> object{runtime::rtMakeHandle(made.get(), &Store::destroyCellObject, runtime::Finalize::InSweep,
                                               Value::fromNull(), &kCellObjectClass)};
    made->object = object.get().rawBits();
    made->cell = kept.get().rawBits();
    made->position = static_cast<uint32_t>(cellObjects_.size());
    cellObjects_.push_back(made.release());
    objectsStale_ = true;
    runtime::rtFreezeObject(object.get());
    return object.get();
}

Value Store::cellOfObject(Value object) {
    if (!object.isObject() || runtime::rtHandleClassTag(object) != &kCellObjectClass) return Value::fromUndefined();
    return Value(static_cast<const CellObject*>(runtime::rtHandleDataAnyRealm(object))->cell);
}

void Store::trace(brass::gc::Tracer& tracer) {
    using Purpose = brass::gc::Tracer::Purpose;
    const Purpose purpose = tracer.purpose();
    for (uint64_t& error : traps_) tracer.visit_weak(&error, kCleared);

    if (purpose == Purpose::Verify) {
        Strong strong(tracer);
        for (Entity* entity : entities_) {
            if (entity->anchor_ == kCleared) continue;
            tracer.visit(&entity->anchor_);
            strong.wrapper(&entity->wrapper_);
            entity->visitEdges(strong);
        }
        for (ExceptionData* exception : exceptions_) {
            if (exception->handle == kCleared) continue;
            const std::vector<ValType>& types = exception->tag->signature().params;
            for (size_t i = 0; i < types.size(); ++i) {
                if (isTaggedType(types[i])) tracer.visit(&exception->payload[i].lo);
            }
        }
        for (CellObject* object : cellObjects_) {
            if (object->object != kCleared) tracer.visit(&object->cell);
        }
        return;
    }

    edges_.clear();
    if (purpose == Purpose::Minor) {
        Strong strong(tracer);
        for (Entity* entity : entities_) {
            strong.wrapper(&entity->wrapper_);
            entity->visitEdges(strong);
        }
    } else {
        Ephemerons ephemerons(edges_);
        for (Entity* entity : entities_) {
            if (entity->anchor_ == kCleared) continue;
            ephemerons.from(entity->anchor_);
            ephemerons.wrapper(&entity->wrapper_);
            entity->visitEdges(ephemerons);
            if (activations_ != 0 || entity->pins_ != 0) tracer.visit(&entity->anchor_);
        }
    }

    // An exception's object may be young: it is a weak key in every collection.
    for (ExceptionData* exception : exceptions_) {
        if (exception->handle == kCleared) continue;
        const std::vector<ValType>& types = exception->tag->signature().params;
        for (size_t i = 0; i < types.size(); ++i) {
            if (isTaggedType(types[i])) {
                edges_.push_back({exception->handle, 0, &exception->payload[i].lo});
            } else if (isFuncFamily(types[i]) && purpose == Purpose::Full) {
                const auto* func = reinterpret_cast<const Func*>(exception->payload[i].lo);
                if (func) edges_.push_back({exception->handle, func->owner->anchor_, nullptr});
            }
        }
        if (purpose == Purpose::Full) {
            edges_.push_back({exception->handle, exception->tag->anchor_, nullptr});
        }
    }

    for (CellObject* object : cellObjects_) {
        if (object->object != kCleared) edges_.push_back({object->object, 0, &object->cell});
    }

    for (Edge& edge : edges_) {
        tracer.visit_ephemeron(&edge.key, edge.slot ? edge.slot : &edge.copy, kCleared, kCleared);
    }
    for (ExceptionData* exception : exceptions_) tracer.visit_weak(&exception->handle, kCleared);
    for (CellObject* object : cellObjects_) tracer.visit_weak(&object->object, kCleared);
    if (purpose == Purpose::Full) {
        for (Entity* entity : entities_) tracer.visit_weak(&entity->anchor_, kCleared);
    }
}

void Store::noteTrap(Value error) {
    traps_[nextTrap_] = error.rawBits();
    nextTrap_ = (nextTrap_ + 1) % static_cast<uint32_t>(traps_.size());
}

bool Store::isTrap(uint64_t bits) const {
    if (bits == kCleared) return false;
    for (uint64_t error : traps_) {
        if (error == bits) return true;
    }
    return false;
}

}  // namespace bronze::wasm
