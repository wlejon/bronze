#include "wasm/api/install.h"
#include "wasm/api/internal.h"

#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/stack_trace.h"
#include "runtime/string.h"
#include "runtime/wasm_hooks.h"

#include <vector>

// The namespace object, the interface objects on it and the state kept for a
// realm and a thread.

namespace bronze::wasm::api {

using runtime::rtArena;
using runtime::rtHeap;
using runtime::rtMakeString;

namespace {

thread_local std::vector<std::unique_ptr<RealmState>> t_realms;
thread_local ThreadState t_thread;
thread_local bool t_threadReady = false;

constexpr size_t indexOf(ClassId id) { return static_cast<size_t>(id); }

RealmState* findRealm(uint32_t slot) {
    for (const auto& state : t_realms) {
        if (state->slot == slot) return state.get();
    }
    return nullptr;
}

// ---------------------------------------------------------------- Errors

constexpr const char* kErrorNames[] = {"CompileError", "LinkError", "RuntimeError", "SuspendError"};

constexpr ClassId errorClassId(ErrorClass kind) {
    return static_cast<ClassId>(static_cast<uint32_t>(ClassId::CompileError) + static_cast<uint32_t>(kind));
}

Value newErrorInstance(ErrorClass kind) {
    RealmState& state = realmState();
    const Value constructor = state.constructors[indexOf(errorClassId(kind))];
    ObjectHeader* made =
        ObjectHeader::create(rtHeap(), rtArena(), constructor.asObject<FunctionHeader>()->instance_shape);
    made->header.flags = HeapKind::Plain;
    Rooted<Value> error{Value::fromObject(made)};
    runtime::rtMarkErrorData(error);
    return error.get();
}

// 20.5.6.1.1, NativeError(message, options), which does without `new` too.
uint64_t errorConstructor(ErrorClass kind, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(made)};
    RootedArgs args{argc, argv};
    RealmState& state = realmState();
    const Value constructor = state.constructors[indexOf(errorClassId(kind))];
    if (self.get().isObject() && self.get().asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
        runtime::rtOrdinaryHasInstance(constructor, self.get())) {
        runtime::rtMarkErrorData(self);
    } else {
        self.set(newErrorInstance(kind));
    }
    if (!args[0].isUndefined()) {
        Rooted<Value> message{runtime::rtValueToString(args[0])};
        define(self, "message", message, /*enumerable=*/false);
    }
    runtime::bronze_install_stack(self.get());
    if (args[1].isObject()) {
        Rooted<Value> key{rtMakeString("cause")};
        if (bronze_has_property(key.get().rawBits(), args[1].rawBits())) {
            Rooted<Value> cause{Value(bronze_elem_get(args[1].rawBits(), key.get().rawBits()))};
            define(self, "cause", cause, /*enumerable=*/false);
        }
    }
    return self.get().rawBits();
}

template <ErrorClass Kind>
uint64_t constructError(uint64_t, uint64_t made, uint32_t argc, const uint64_t* argv) {
    return errorConstructor(Kind, made, argc, argv);
}

Value makeErrorHook(ErrorClass kind, const std::string& message) {
    Rooted<Value> error{newErrorInstance(kind)};
    Rooted<Value> text{rtMakeString(message)};
    define(error, "message", text, /*enumerable=*/false);
    runtime::bronze_install_stack(error.get());
    return error.get();
}

Value exceptionPrototypeHook() { return classPrototype(ClassId::Exception); }

// ---------------------------------------------------------------- Building

StringHeader* arenaString(std::string_view text) {
    Rooted<Value> string{rtMakeString(text)};
    return StringHeader::internToArena(rtArena(), string.get().asString<StringHeader>());
}

Value newObject(Rooted<Value>& prototype) {
    ObjectHeader* made = ObjectHeader::create(rtHeap(), rtArena(), runtime::rtNewProgramRootShape(prototype.get()));
    made->header.flags = HeapKind::Plain;
    return Value::fromObject(made);
}

// The class's constructor function over its prototype, each naming the other.
Value makeConstructor(bronze_fn_code code, const char* name, uint32_t length, Rooted<Value>& prototype) {
    StringHeader* nameText = arenaString(name);
    FunctionHeader* fn = FunctionHeader::create(
        rtHeap(), code, Value::fromUndefined(), 0,
        BRONZE_ABI_FN_FLAGS_ORDINARY | BRONZE_ABI_FN_FLAG_NATIVE | BRONZE_ABI_FN_FLAG_NEEDS_ENV);
    fn->env_record = prototype.get();
    fn->name = nameText;
    fn->length = length;
    fn->prototype = prototype.get();
    fn->prototype_readonly = true;
    fn->instance_shape = runtime::rtNewProgramRootShape(prototype.get());
    Rooted<Value> constructor{Value::fromObject(fn)};
    define(prototype, "constructor", constructor, /*enumerable=*/false);
    return constructor.get();
}

void addMethods(Rooted<Value>& object, std::span<const Method> methods) {
    for (const Method& method : methods) {
        Rooted<Value> fn{makeFunction(method.code, method.name, method.length, Value::fromUndefined())};
        define(object, method.name, fn);
    }
}

// `parentPrototype` is what the class's prototype inherits from.
void addClass(RealmState& state, ClassId id, const ClassSpec& spec,
              Value (*parentPrototype)() = &runtime::rtObjectPrototype) {
    ShadowStackFrame frame;
    Rooted<Value> parent{parentPrototype()};
    Rooted<Value> prototype{newObject(parent)};
    Rooted<Value> constructor{makeConstructor(spec.construct, spec.name, spec.length, prototype)};
    addMethods(prototype, spec.methods);
    for (const Attribute& attribute : spec.attributes) {
        Rooted<Value> key{rtMakeString(attribute.name)};
        Rooted<Value> getter{makeFunction(attribute.get, std::string("get ") + attribute.name, 0,
                                          Value::fromUndefined())};
        Rooted<Value> setter{Value::fromUndefined()};
        if (attribute.set) {
            setter.set(makeFunction(attribute.set, std::string("set ") + attribute.name, 1,
                                    Value::fromUndefined()));
        }
        ObjectHeader::defineAccessor(rtHeap(), rtArena(), prototype, key, getter, setter, /*enumerable=*/true);
    }
    runtime::rtDefineToStringTag(prototype, (std::string("WebAssembly.") + spec.name).c_str());
    if (!spec.statics.empty()) {
        runtime::rtEnsureFunctionProperties(constructor);
        addMethods(constructor, spec.statics);
    }
    state.prototypes[indexOf(id)] = prototype.get();
    state.constructors[indexOf(id)] = constructor.get();
    Rooted<Value> object{state.namespaceObject};
    define(object, spec.name, constructor, /*enumerable=*/false);
}

void addErrorClass(RealmState& state, ErrorClass kind, bronze_fn_code code) {
    ShadowStackFrame frame;
    const char* name = kErrorNames[static_cast<size_t>(kind)];
    Rooted<Value> error{runtime::rtErrorConstructor("Error")};
    Rooted<Value> errorPrototype{error.get().asObject<FunctionHeader>()->prototype};
    Rooted<Value> prototype{newObject(errorPrototype)};
    Rooted<Value> constructor{makeConstructor(code, name, 1, prototype)};
    constructor.get().asObject<FunctionHeader>()->parent = error.get();
    Rooted<Value> nameText{rtMakeString(name)};
    define(prototype, "name", nameText, /*enumerable=*/false);
    Rooted<Value> empty{rtMakeString("")};
    define(prototype, "message", empty, /*enumerable=*/false);
    state.prototypes[indexOf(errorClassId(kind))] = prototype.get();
    state.constructors[indexOf(errorClassId(kind))] = constructor.get();
    Rooted<Value> object{state.namespaceObject};
    define(object, name, constructor, /*enumerable=*/false);
}

void prepareThread() {
    if (t_threadReady) return;
    t_threadReady = true;
    rtHeap().add_root_source([](const Heap::RootVisitor& visit) {
        for (const auto& state : t_realms) {
            visit(state->namespaceObject);
            visit(state->jsTag);
            for (Value& value : state->constructors) visit(value);
            for (Value& value : state->prototypes) visit(value);
        }
        visit(t_thread.exportsOf);
        visit(t_thread.stackOf);
        visit(t_thread.suspendingOf);
    });
    setHooks({&makeErrorHook, &exceptionPrototypeHook});
}

void dropRealm(Realm* realm) {
    const uint32_t slot = realm->slot();
    dropPromisingStacks(slot);
    std::erase_if(t_realms, [slot](const auto& state) { return state->slot == slot; });
}

Value namespaceOfRealm() { return realmState().namespaceObject; }

}  // namespace

RealmState& realmState() {
    ShadowStackFrame frame;
    const uint32_t slot = rtCurrentRealm()->slot();
    if (RealmState* found = findRealm(slot)) return *found;
    prepareThread();
    t_realms.push_back(std::make_unique<RealmState>());
    RealmState& state = *t_realms.back();
    state.slot = slot;

    Rooted<Value> objectPrototype{runtime::rtObjectPrototype()};
    Rooted<Value> object{newObject(objectPrototype)};
    state.namespaceObject = object.get();
    addMethods(object, namespaceMethods());
    addClass(state, ClassId::Module, moduleClass());
    addClass(state, ClassId::Instance, instanceClass());
    addClass(state, ClassId::Memory, memoryClass());
    addClass(state, ClassId::Table, tableClass());
    addClass(state, ClassId::Global, globalClass());
    addClass(state, ClassId::Tag, tagClass());
    addClass(state, ClassId::Exception, exceptionClass());
    addClass(state, ClassId::Suspending, suspendingClass());
    addClass(state, ClassId::Function, functionClass(), &runtime::rtFunctionPrototypeObject);
    addErrorClass(state, ErrorClass::CompileError, &constructError<ErrorClass::CompileError>);
    addErrorClass(state, ErrorClass::LinkError, &constructError<ErrorClass::LinkError>);
    addErrorClass(state, ErrorClass::RuntimeError, &constructError<ErrorClass::RuntimeError>);
    addErrorClass(state, ErrorClass::SuspendError, &constructError<ErrorClass::SuspendError>);

    Rooted<Value> tagPrototype{state.prototypes[indexOf(ClassId::Tag)]};
    state.jsTag = jsTagHandle(tagPrototype);
    Rooted<Value> key{rtMakeString("JSTag")};
    Rooted<Value> getter{makeFunction(
        [](uint64_t, uint64_t, uint32_t, const uint64_t*) -> uint64_t { return realmState().jsTag.rawBits(); },
        "get JSTag", 0, Value::fromUndefined())};
    Rooted<Value> setter{Value::fromUndefined()};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), object, key, getter, setter, /*enumerable=*/true);
    runtime::rtDefineToStringTag(object, "WebAssembly");
    return state;
}

Value classPrototype(ClassId id) { return realmState().prototypes[indexOf(id)]; }

ThreadState& threadState() {
    prepareThread();
    return t_thread;
}

TagObject* jsTag() {
    ThreadState& thread = threadState();
    if (!thread.jsTag) {
        const ValType payload[] = {ValType::ExternRef};
        Pinned<TagObject> tag = TagObject::create(internSignature(payload, {}));
        tag->retain();
        thread.jsTag = tag.get();
    }
    return thread.jsTag;
}

Value weakGet(Value map, Value key) {
    if (!map.isObject() || !key.isObject()) return Value::fromUndefined();
    return Value(runtime::rtWeakCollectionOp(map.rawBits(), key.rawBits(), BRONZE_ABI_COLLECTION_WEAKMAP_GET));
}

void weakSet(Value& map, Rooted<Value>& key, Rooted<Value>& value) {
    if (!map.isObject()) map = runtime::rtNewWeakMap();
    runtime::rtWeakCollectionSet(map.rawBits(), key.get().rawBits(), value.get().rawBits(),
                                 BRONZE_ABI_COLLECTION_WEAKMAP_SET);
}

void define(Rooted<Value>& object, const char* name, Rooted<Value>& value, bool enumerable) {
    Rooted<Value> key{rtMakeString(name)};
    object.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, value, /*ic=*/nullptr, enumerable,
                                                   /*defineOwn=*/true);
}

Value get(Rooted<Value>& object, const char* name) {
    const Value key = rtMakeString(name);
    return Value(bronze_elem_get(object.get().rawBits(), key.rawBits()));
}

Value makeFunction(bronze_fn_code code, std::string_view name, uint32_t length, Value env) {
    Rooted<Value> envRoot{env};
    StringHeader* nameText = arenaString(name);
    uint32_t flags = BRONZE_ABI_FN_FLAG_NATIVE;
    if (!env.isUndefined()) flags |= BRONZE_ABI_FN_FLAG_NEEDS_ENV;
    FunctionHeader* fn = FunctionHeader::create(rtHeap(), code, Value::fromUndefined(), 0, flags);
    fn->env_record = envRoot.get();
    fn->name = nameText;
    fn->length = length;
    return Value::fromObject(fn);
}

Value plainObject() { return Value(bronze_create_object()); }

}  // namespace bronze::wasm::api

namespace bronze::wasm {

void installWebAssembly() {
    static const bool installed = [] {
        static constexpr runtime::WasmHooks kHooks{&api::namespaceOfRealm, &isMemoryBuffer,
                                                   &api::resizeMemoryBuffer, &api::cloneValue};
        rtAddRealmDestroyHook(&api::dropRealm);
        runtime::rtSetWasmHooks(&kHooks);
        return true;
    }();
    static_cast<void>(installed);
}

namespace {
// In the shared runtime, whose objects are linked whole, this is what installs
// the API; an executable of static libraries calls installWebAssembly itself.
[[maybe_unused]] const bool g_installed = (installWebAssembly(), true);
}  // namespace

}  // namespace bronze::wasm
