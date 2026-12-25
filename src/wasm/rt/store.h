#pragma once

#include "wasm/rt/runtime.h"

#include <brass/gc/tracer.hpp>

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

// The thread's entities and what the collector is told of them. Internal to
// the runtime; runtime.h describes the lifetimes this gives.

namespace bronze::wasm {

// What an entity reports of itself to the collector, once per collection.
class EdgeVisitor {
public:
    // A slot holding a JS value the entity keeps alive.
    virtual void value(uint64_t* slot) = 0;
    // Another entity it keeps alive. May be null, and may repeat.
    virtual void entity(const Entity* held) = 0;
    // A slot holding the JS object that stands for (part of) the entity: each
    // keeps the other.
    virtual void wrapper(uint64_t* slot) = 0;

protected:
    ~EdgeVisitor() = default;
};

class Store {
public:
    // The calling thread's, made on first use.
    static Store& current();
    // Null before the first use and once the thread is ending.
    static Store* existing();

    // Takes ownership of `entity`, giving it its cell. Allocates, so what the
    // entity holds of the JS heap must be rooted or set afterwards.
    template <typename T>
    Pinned<T> adopt(T* entity) {
        adoptEntity(entity);
        return Pinned<T>(entity);
    }

    ThreadContext* context() { return &context_; }
    Hooks& hooks() { return hooks_; }

    // While one lives, WebAssembly may be running and every entity stays.
    class Activation {
    public:
        explicit Activation(Store& store) : store_(store) { ++store_.activations_; }
        ~Activation() { --store_.activations_; }
        Activation(const Activation&) = delete;
        Activation& operator=(const Activation&) = delete;

    private:
        Store& store_;
    };

    void addException(ExceptionData* exception) {
        exception->position = static_cast<uint32_t>(exceptions_.size());
        exceptions_.push_back(exception);
    }
    static void destroyException(void* exception);

    // The object JS code sees for a struct or array, made when there is none.
    Value objectForCell(Value cell);
    // The struct or array such an object stands for, or undefined.
    static Value cellOfObject(Value object);

    // The errors traps made, the newest few: the ones no catch clause of
    // WebAssembly sees, however far JS code carried them before.
    void noteTrap(Value error);
    bool isTrap(uint64_t bits) const;

    const std::vector<Entity*>& entities() const { return entities_; }

    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

private:
    Store();

    struct Edge {
        uint64_t key = 0;
        uint64_t copy = 0;
        uint64_t* slot = nullptr;  // `copy` when null
    };
    class Strong;
    class Ephemerons;

    // An object for a cell. The object keeps the cell, not the other way round:
    // it is frozen, so once JS code has let go of it another is as good.
    struct CellObject {
        uint64_t object = 0;
        uint64_t cell = 0;
        uint32_t position = 0;
    };
    static void destroyCellObject(void* object);

    void adoptEntity(Entity* entity);
    static void destroyEntity(void* entity);
    void trace(brass::gc::Tracer& tracer);

    std::vector<Entity*> entities_;
    std::vector<ExceptionData*> exceptions_;
    std::vector<CellObject*> cellObjects_;
    // Those by their cell's bits, made anew once a collection has moved objects
    // or one of them is gone.
    std::unordered_map<uint64_t, CellObject*> objectByCell_;
    uint64_t objectsEpoch_ = 0;
    bool objectsStale_ = false;
    // The current collection's ephemerons. Their keys and copied values live
    // here, one pair to each, because a dead key overwrites both.
    std::vector<Edge> edges_;
    std::array<uint64_t, 8> traps_;
    uint32_t nextTrap_ = 0;
    uint32_t activations_ = 0;
    Hooks hooks_;
    ThreadContext context_;
};

}  // namespace bronze::wasm
