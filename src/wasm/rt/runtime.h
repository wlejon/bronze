#pragma once

#include "runtime/value.h"
#include "wasm/compile/compile.h"
#include "wasm/rt/abi.h"
#include "wasm/rt/signature.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace bronze::runtime {
struct SharedBufferBlock;
}

// The WebAssembly runtime: instances, memories, tables, globals, tags, host
// functions and exceptions, for the code compile/compile.h produces.
//
// Threads. A CompiledModule is immutable and may be instantiated on any
// thread. Everything else here belongs to the thread that made it, as the JS
// values it holds do. A shared memory crosses threads as its
// SharedBufferBlock (MemoryObject::sharedBlock), of which each thread makes
// a MemoryObject of its own.
//
// Lifetime. The objects are native, and bronze's collector decides when each
// dies. Every one (an Entity) has a cell in the JS heap that stands for it.
// The collector is told what each entity holds: an instance its imports,
// memories, tables, globals and tags; a table or a global the functions and JS
// values in it; a function its instance. An entity whose cell a full collection
// finds unreachable is destroyed. It is reachable when
//   - C++ holds a Pinned<> of it (or a retain()),
//   - its JS wrapper is reachable (setWrapper), or
//   - a reachable entity holds it.
// While a call into WebAssembly is running on the thread, every entity is
// reachable, so a `const Func*` in a compiled frame or taken out of a table
// stays good for that long.
//
// The wrapper is the JS object the API made for an entity: `new
// WebAssembly.Memory()`'s object for a MemoryObject. setWrapper ties the two
// lives together: either keeps the other, a cycle the collector sees through.
// So the wrapper needs no finalizer and may hold the Entity* as a plain
// pointer (a runtime::rtMakeHandle with no destructor), and `wrapper()` gives
// the same object back with every property a program put on it.
//
// JS values. An externref is any JS value; null is JS null. An exnref is the
// thrown value itself. A Slot carries one as raw bits, which go stale at the
// next allocation: read them into a Rooted<> first. Values stored through this
// header (table and global elements, exception payloads) are kept alive and
// updated by the collector.
//
// Errors. A failure the specification makes a JS exception is thrown as one
// (runtime/exception.h), built by the thread's Hooks. Every function here that
// can throw or allocate needs an open ShadowStackFrame, as any runtime call
// does; callFunc and instantiate open their own.

namespace bronze::wasm {

enum class ErrorClass : uint8_t { CompileError, LinkError, RuntimeError, SuspendError };

// What the JS API supplies, per thread. Without it the errors are plain Error
// objects and exceptions have no prototype.
struct Hooks {
    // A new instance of the WebAssembly.* error class.
    Value (*makeError)(ErrorClass kind, const std::string& message) = nullptr;
    // WebAssembly.Exception.prototype, for an exception thrown by `throw`.
    Value (*exceptionPrototype)() = nullptr;
};
void setHooks(const Hooks& hooks);

Value makeError(ErrorClass kind, const std::string& message);
[[noreturn]] void throwError(ErrorClass kind, const std::string& message);

// Raises the trap: a RuntimeError no `catch_all` catches.
[[noreturn]] void raiseTrap(Trap trap);

class EdgeVisitor;

class Entity {
public:
    enum class Kind : uint8_t { Instance, Memory, Table, Global, Tag, HostFunction };

    Entity(const Entity&) = delete;
    Entity& operator=(const Entity&) = delete;

    Kind kind() const { return kind_; }

    // Undefined until set. Set once, by the JS API.
    Value wrapper() const { return Value(wrapper_); }
    void setWrapper(Value object) { wrapper_ = object.rawBits(); }

    // The JS value that stands for the entity: what the JS heap holds it by. No
    // JS code may get it.
    Value anchor() const { return Value(anchor_); }

    // Counts of C++ holders; Pinned<> is the usual way.
    void retain() { ++pins_; }
    void release() { --pins_; }

protected:
    explicit Entity(Kind kind) : kind_(kind) {}
    virtual ~Entity() = default;

private:
    friend class Store;
    virtual void visitEdges(EdgeVisitor&) {}

    Kind kind_;
    uint32_t pins_ = 0;
    uint32_t position_ = 0;  // in the store's list
    uint64_t anchor_ = 0;    // the cell that stands for the entity
    uint64_t wrapper_ = 0xFFFF000000000003ull;
};

// Keeps an entity alive from C++. For a stack or a global; an entity held by
// an object a JS value owns is kept by its wrapper instead, since a pin is a
// root the collector cannot see through.
template <typename T>
class Pinned {
public:
    Pinned() = default;
    explicit Pinned(T* entity) : entity_(entity) {
        if (entity_) entity_->retain();
    }
    Pinned(Pinned&& other) noexcept : entity_(std::exchange(other.entity_, nullptr)) {}
    Pinned& operator=(Pinned&& other) noexcept {
        std::swap(entity_, other.entity_);
        return *this;
    }
    ~Pinned() {
        if (entity_) entity_->release();
    }

    T* get() const { return entity_; }
    T* operator->() const { return entity_; }
    T& operator*() const { return *entity_; }
    explicit operator bool() const { return entity_ != nullptr; }

private:
    T* entity_ = nullptr;
};

// ---------------------------------------------------------------- Memory

struct MemoryBlock;

class MemoryObject final : public Entity {
public:
    // Limits in pages. Null when the reservation or the first commit fails; the
    // JS API reports that as a RangeError.
    static Pinned<MemoryObject> create(const Limits& limits);
    // Another thread's shared memory. Takes its own reference to `block`.
    static Pinned<MemoryObject> createOverShared(runtime::SharedBufferBlock* block, const Limits& limits);

    const Limits& limits() const { return limits_; }
    uint8_t* base() const { return data_.base; }
    uint64_t byteLength() const;
    uint64_t pages() const { return byteLength() >> 16; }

    // The size in pages before, or -1 with nothing changed when the memory
    // cannot grow by `deltaPages`. On success, 0 pages included, the memory's
    // ArrayBuffer is detached and the next buffer() makes another over the same
    // bytes, now longer. A shared memory's buffer keeps its length instead and
    // is replaced. A resizable buffer is kept and takes the new length.
    int64_t grow(uint64_t deltaPages);

    // The `buffer` property: one ArrayBuffer (SharedArrayBuffer for a shared
    // memory) until the memory grows. It shares the bytes and keeps them alive
    // on its own, so a view may outlive the memory. Throws a RangeError for a
    // memory longer than a JS buffer can be (2 GiB). The JS API must refuse to
    // detach it by other means (`transfer`, a postMessage transfer list):
    // isMemoryBuffer says whether a buffer is one of these.
    Value buffer();
    // Makes buffer() a resizable ArrayBuffer (a growable SharedArrayBuffer),
    // which lasts through growth, or one of fixed length again. A change
    // detaches the unshared buffer there was. The program may resize a
    // resizable one, which the JS API answers with grow().
    void setResizable(bool resizable);
    bool isResizable() const { return resizable_; }
    bool ownsBuffer(Value buffer) const { return buffer.rawBits() == buffer_; }

    // Of a shared memory, for postMessage; the reference is this object's.
    runtime::SharedBufferBlock* sharedBlock() const { return shared_; }

    const MemoryData* data() const { return &data_; }

private:
    friend class Store;
    friend class Instance;
    explicit MemoryObject(const Limits& limits) : Entity(Kind::Memory), limits_(limits) {}
    ~MemoryObject() override;
    void visitEdges(EdgeVisitor& visitor) override;
    // Lets go of the buffer, detaching it unless it is shared.
    void dropBuffer();
    // Brings the resizable buffer to the memory's length.
    void refreshBuffer();

    MemoryData data_;
    Limits limits_;
    MemoryBlock* block_ = nullptr;
    runtime::SharedBufferBlock* shared_ = nullptr;
    uint64_t buffer_ = 0xFFFF000000000003ull;
    bool resizable_ = false;
};

// The memory whose buffer() is `buffer` at present, or null.
MemoryObject* memoryOfBuffer(Value buffer);
// Whether `buffer` is an unshared ArrayBuffer some memory's buffer() returned
// and growth has not detached.
bool isMemoryBuffer(Value buffer);

// ---------------------------------------------------------------- Table

class TableObject final : public Entity {
public:
    // Limits in elements. `initial` is every element's first value: 0 or a
    // `const Func*` for funcref, a JS value's bits otherwise.
    static Pinned<TableObject> create(ValType element, const Limits& limits, uint64_t initial);

    ValType element() const { return element_; }
    const Limits& limits() const { return limits_; }
    uint64_t size() const { return elements_.size(); }

    // For an `index` below size(). A funcref's bits are its `const Func*`.
    uint64_t get(uint64_t index) const { return elements_[static_cast<size_t>(index)]; }
    void set(uint64_t index, uint64_t bits) { elements_[static_cast<size_t>(index)] = bits; }

    // The size before, or -1 with nothing changed. `bits` fills the new
    // elements and is read before anything allocates.
    int64_t grow(uint64_t delta, uint64_t bits);

    TableData* data() { return &data_; }

private:
    friend class Store;
    TableObject(ValType element, const Limits& limits)
        : Entity(Kind::Table), element_(element), limits_(limits) {}
    void visitEdges(EdgeVisitor& visitor) override;

    TableData data_;
    ValType element_;
    Limits limits_;
    std::vector<uint64_t> elements_;
};

// ---------------------------------------------------------------- Global, Tag

class GlobalObject final : public Entity {
public:
    static Pinned<GlobalObject> create(ValType type, bool isMutable, const Slot& initial);

    ValType type() const { return type_; }
    bool isMutable() const { return mutable_; }
    Slot get() const { return *cell_; }
    void set(const Slot& value) { *cell_ = value; }

    Slot* cell() { return cell_; }

private:
    friend class Store;
    friend class Instance;
    GlobalObject(ValType type, bool isMutable)
        : Entity(Kind::Global), type_(type), mutable_(isMutable) {}
    void visitEdges(EdgeVisitor& visitor) override;

    ValType type_;
    bool mutable_;
    Slot own_;
    Slot* cell_ = &own_;
    // The instance whose data holds the cell, for a global a module defines.
    Entity* home_ = nullptr;
};

class TagObject final : public Entity {
public:
    // `typeId` as HostFunction::create has it.
    static Pinned<TagObject> create(const Signature* signature, uint32_t typeId = kNoIndex);
    // The payload's types are its parameters.
    const Signature& signature() const { return *signature_; }
    uint32_t typeId() const { return typeId_; }

private:
    friend class Store;
    TagObject(const Signature* signature, uint32_t typeId)
        : Entity(Kind::Tag), signature_(signature), typeId_(typeId) {}
    const Signature* signature_;
    uint32_t typeId_;
};

// ---------------------------------------------------------------- Functions

// One call from WebAssembly to a host function, as its callback sees it. Every
// JS value it hands out or takes is rooted for the call.
class HostCall {
public:
    HostCall(const HostFunction& function, Slot* slots, Value* refs)
        : function_(function), slots_(slots), refs_(refs) {}

    const Signature& signature() const;
    uint32_t argCount() const { return static_cast<uint32_t>(signature().params.size()); }

    // A number, a v128 or a funcref (as bits, a `const Func*`).
    const Slot& arg(uint32_t i) const { return slots_[i]; }
    // An externref or exnref.
    Value argRef(uint32_t i) const { return refs_[1 + i]; }

    // The function's `target` value and `user` pointer.
    Value target() const { return refs_[0]; }
    void* user() const;

    // Results not set are zero and null.
    void setResult(uint32_t i, const Slot& value) { slots_[argCount() + i] = value; }
    void setResultRef(uint32_t i, Value value) { refs_[1 + argCount() + i] = value; }

private:
    const HostFunction& function_;
    Slot* slots_;
    Value* refs_;
};

// Throws to raise a JS exception in the calling WebAssembly code.
using HostCallback = void (*)(HostCall& call);

class HostFunction final : public Entity {
public:
    // A function WebAssembly code can import or hold in a table. `target` is a
    // JS value kept with it, the imported callable for the JS API's use.
    // `user` is passed through; `freeUser`, if given, gets it when the function
    // dies, inside a collection, so it may not touch the JS heap.
    // `typeId` is the function's declared type (type_registry.h); kNoIndex is
    // the plain one of the signature.
    static Pinned<HostFunction> create(const Signature* signature, HostCallback callback, Value target,
                                       void* user = nullptr, void (*freeUser)(void*) = nullptr,
                                       uint32_t typeId = kNoIndex);

    const Func* func() const { return &func_; }
    Value target() const { return Value(target_); }

private:
    friend class Store;
    friend class HostCall;
    friend void hostCall(HostInstance* instance, Slot* slots);
    HostFunction() : Entity(Kind::HostFunction) {}
    ~HostFunction() override;
    void visitEdges(EdgeVisitor& visitor) override;

    HostInstance instance_;
    Func func_;
    HostCallback callback_ = nullptr;
    void* user_ = nullptr;
    void (*freeUser_)(void*) = nullptr;
    uint64_t target_ = 0xFFFF000000000003ull;
};

// The JS function object for a function, exported or read out of a table:
// undefined until setFuncWrapper gives it one. As with Entity::setWrapper, the
// object and the function keep each other alive.
inline Value funcWrapper(const Func* func) { return Value(func->wrapper); }
void setFuncWrapper(const Func* func, Value object);
// Keeps the function's owner, and so the function, alive.
inline Pinned<Entity> pinFunc(const Func* func) { return Pinned<Entity>(func ? func->owner : nullptr); }

// Calls a function from C++. `args` are its parameters in order, converted
// already; `results` gets one slot per result. References in `args` are read
// before anything allocates, and those in `results` must be rooted before
// anything else does. A trap or an exception leaves as the JS throw it is. The
// caller keeps the function alive (its wrapper, or pinFunc).
void callFunc(const Func* func, std::span<const Slot> args, std::span<Slot> results);

// ---------------------------------------------------------------- Instances

// An import's or export's value.
struct Extern {
    ExternKind kind = ExternKind::Function;
    const Func* func = nullptr;  // Function
    Entity* entity = nullptr;    // the others: the *Object of the kind

    static Extern of(const Func* f) { return {ExternKind::Function, f, nullptr}; }
    static Extern of(TableObject* t) { return {ExternKind::Table, nullptr, t}; }
    static Extern of(MemoryObject* m) { return {ExternKind::Memory, nullptr, m}; }
    static Extern of(GlobalObject* g) { return {ExternKind::Global, nullptr, g}; }
    static Extern of(TagObject* t) { return {ExternKind::Tag, nullptr, t}; }
};

class Instance final : public Entity {
public:
    // Instantiates the module: one import per Module::imports, in order, which
    // the caller has made of the JS values and keeps alive over the call. Throws
    // a LinkError for an import that does not fit, a RuntimeError for an active
    // segment out of bounds, and whatever the start function throws, which this
    // runs. A HostFunction for a JS callable is made with the import's own type:
    // signatureOf(module, Module::functions[import.index].type).
    static Pinned<Instance> instantiate(std::shared_ptr<const CompiledModule> module,
                                        std::span<const Extern> imports);

    const CompiledModule& compiled() const { return *module_; }
    // The value of Module::exports[i]. The same object each time.
    Extern exportAt(uint32_t i);

    // For the runtime's helpers.
    InstanceData* data() const { return data_; }
    std::span<const uint8_t> dataSegment(uint32_t i) const;
    std::span<const uint64_t> elementSegment(uint32_t i) const;
    void dropData(uint32_t i) { droppedData_[i] = true; }
    void dropElements(uint32_t i) { elements_[i] = {}; }
    TableObject* table(uint32_t i) const { return tables_[i]; }
    MemoryObject* memory(uint32_t i) const { return memories_[i]; }

private:
    friend class Store;
    friend void setFuncWrapper(const Func* func, Value object);
    explicit Instance(std::shared_ptr<const CompiledModule> module);
    ~Instance() override;
    void visitEdges(EdgeVisitor& visitor) override;

    void link(std::span<const Extern> imports);
    void define();
    void initialize();
    class ConstStack;
    Slot evaluate(const ConstExpr& expression) const;
    void evaluateAggregate(const Instr& in, ConstStack& stack) const;
    Slot* globalCell(uint32_t index) const;
    template <typename T>
    T* array(uint32_t offset) const {
        return reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(data_) + offset);
    }

    std::shared_ptr<const CompiledModule> module_;
    InstanceData* data_ = nullptr;
    std::vector<Entity*> held_;  // imported functions' owners
    std::vector<TableObject*> tables_;
    std::vector<MemoryObject*> memories_;
    std::vector<TagObject*> tags_;
    std::vector<GlobalObject*> globals_;  // null for a defined one not yet exported
    std::vector<uint32_t> refGlobals_;    // defined globals of reference type
    std::vector<Func> funcs_;             // the defined functions a reference can name
    std::vector<const Func*> wrapped_;    // those with a JS function object
    std::vector<std::vector<uint64_t>> elements_;  // element segments, empty once dropped
    std::vector<bool> droppedData_;
};

// The process-wide signature of the module's type index.
const Signature* signatureOf(const Module& module, uint32_t type);

// ---------------------------------------------------------------- Exceptions

// What a WebAssembly exception carries. The JS object standing for it (the
// exnref) is a native handle: it is made on Hooks::exceptionPrototype.
struct ExceptionData {
    TagObject* tag = nullptr;
    std::vector<Slot> payload;  // one per tag parameter
    uint64_t handle = 0;        // the object's bits, for the collector
    uint32_t position = 0;      // in the thread's list
};

// A WebAssembly.Exception. References in `payload` are read before anything
// allocates. Throw it with runtime::rtThrow.
Value makeException(TagObject* tag, std::span<const Slot> payload);
// The exception `value` stands for, or null for any other JS value. Good while
// `value` is reachable.
const ExceptionData* exceptionOf(Value value);

}  // namespace bronze::wasm
