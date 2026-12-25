#include "wasm/api/internal.h"

#include "runtime/heap.h"
#include "runtime/native_handle.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/shape.h"

#include <utility>

// The handles that stand for modules and entities, and what a constructor and
// a method ask of their receiver.

namespace bronze::wasm::api {

namespace {

// Aligned because the runtime keeps marks in the low bits of a class tag.
struct alignas(8) ClassTag {
    const char* name;
};
const ClassTag kClassTags[kClassCount] = {
    {"Module"}, {"Instance"},  {"Memory"},       {"Table"},     {"Global"},
    {"Tag"},    {"Exception"}, {"CompileError"}, {"LinkError"}, {"RuntimeError"},
    {"SuspendError"}, {"Suspending"}, {"Function"},
};
// What a Suspending's handle points at: its function is in a WeakMap.
char g_suspendingData = 0;

const ClassTag* tagOf(ClassId id) { return &kClassTags[static_cast<size_t>(id)]; }

ClassId classOf(Entity::Kind kind) {
    switch (kind) {
        case Entity::Kind::Instance: return ClassId::Instance;
        case Entity::Kind::Memory: return ClassId::Memory;
        case Entity::Kind::Table: return ClassId::Table;
        case Entity::Kind::Global: return ClassId::Global;
        case Entity::Kind::Tag:
        case Entity::Kind::HostFunction: break;
    }
    return ClassId::Tag;
}

void destroyModule(void* data) { delete static_cast<ModuleData*>(data); }

}  // namespace

Value newTargetPrototype(uint64_t env, uint64_t made, const char* className) {
    const Value self{made};
    if (self.isObject() && self.asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
        !runtime::rtIsHandle(self)) {
        const Shape* shape = self.asObject<ObjectHeader>()->shape;
        const Value first = shape ? shape->prototypeValue() : Value::fromUndefined();
        // A handle is only born on a plain prototype, so the walk ends at
        // anything else.
        for (Value link = first; link.isObject();) {
            if (link.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) break;
            if (link.rawBits() == env) return first;
            const Shape* next = link.asObject<ObjectHeader>()->shape;
            link = next ? next->prototypeValue() : Value::fromUndefined();
        }
    }
    runtime::rtThrowTypeError(std::string("WebAssembly.") + className + " must be invoked with 'new'");
}

void throwBadReceiver(ClassId id, const char* where) {
    runtime::rtThrowTypeError(std::string("WebAssembly.") + where + ": Receiver is not a WebAssembly." +
                              tagOf(id)->name);
}

Value wrapNew(Entity* entity, ClassId id, Rooted<Value>& prototype) {
    const Value handle =
        runtime::rtMakeHandle(entity, nullptr, runtime::Finalize::InSweep, prototype.get(), tagOf(id));
    entity->setWrapper(handle);
    return handle;
}

Value wrapperOf(Entity* entity) {
    if (entity == threadState().jsTag) return realmState().jsTag;
    if (!entity->wrapper().isUndefined()) return entity->wrapper();
    const ClassId id = classOf(entity->kind());
    const Pinned<Entity> keep{entity};
    Rooted<Value> prototype{classPrototype(id)};
    return wrapNew(entity, id, prototype);
}

Value jsTagHandle(Rooted<Value>& prototype) {
    TagObject* tag = jsTag();
    return runtime::rtMakeHandle(static_cast<Entity*>(tag), nullptr, runtime::Finalize::InSweep, prototype.get(),
                                 tagOf(ClassId::Tag));
}

Entity* entityOf(Value value, ClassId id) {
    if (!value.isObject() || runtime::rtHandleClassTag(value) != tagOf(id)) return nullptr;
    return static_cast<Entity*>(runtime::rtHandleData(value));
}

bool BuiltinOptions::supplies(const wasm::Module& module, const Import& import) const {
    const std::string_view from = module.text(import.module);
    if (constants && import.kind == ExternKind::Global && from == constantsModule) return true;
    return jsString && import.kind == ExternKind::Function && from == kJsStringModule &&
           isJsStringBuiltin(module.text(import.name));
}

Value makeSuspending(Rooted<Value>& function, Rooted<Value>& prototype) {
    Rooted<Value> object{runtime::rtMakeHandle(&g_suspendingData, nullptr, runtime::Finalize::InSweep,
                                               prototype.get(), tagOf(ClassId::Suspending))};
    weakSet(threadState().suspendingOf, object, function);
    return object.get();
}

Value suspendingTarget(Value value) {
    if (!value.isObject() || runtime::rtHandleClassTag(value) != tagOf(ClassId::Suspending)) {
        return Value::fromUndefined();
    }
    return weakGet(threadState().suspendingOf, value);
}

Value makeModule(const ModuleData& data, Rooted<Value>& prototype) {
    auto copy = std::make_unique<ModuleData>(data);
    const Value handle = runtime::rtMakeHandle(copy.get(), &destroyModule, runtime::Finalize::InSweep,
                                               prototype.get(), tagOf(ClassId::Module));
    static_cast<void>(copy.release());
    return handle;
}

const ModuleData* moduleOf(Value value) {
    if (!value.isObject() || runtime::rtHandleClassTag(value) != tagOf(ClassId::Module)) return nullptr;
    return static_cast<const ModuleData*>(runtime::rtHandleData(value));
}

bool isApiObject(Value value) {
    if (!value.isObject()) return false;
    if (exceptionOf(value)) return true;
    const void* tag = runtime::rtHandleClassTag(value);
    for (const ClassTag& known : kClassTags) {
        if (tag == &known) return true;
    }
    return false;
}

}  // namespace bronze::wasm::api
