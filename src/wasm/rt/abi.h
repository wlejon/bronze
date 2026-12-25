#pragma once

#include "wasm/module.h"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

// The records compiled WebAssembly code reads and writes by offset, and the
// traps it raises. Every struct here is standard layout; the lowering takes
// the offsets with offsetof, so a field may move but not change its width.
//
// Calling convention of a compiled function:
//
//   (i64 instance, parameters...) -> first result
//
// `instance` is Func::instance. i32, i64, f32 and f64 travel as themselves, a
// function reference as the `const Func*` in an i64 (0 for null), any other
// reference as the bits of a JS value in a `tagged` (which is what lets the
// collector find and update it in a frame), and a v128 parameter as two i64.
// An i31 is its number, and a struct or array its cell (type_registry.h), which
// JS code never gets: it sees the object externalize() makes. The results
// after the first are left in ThreadContext::results, each at its own index; a
// function whose first result is a v128 returns nothing and leaves all of them
// there. The caller reads them before anything else runs.

namespace bronze::wasm {

// One WebAssembly value of any type, 16 bytes: a v128, or a narrower value in
// the low bytes. An externref or exnref is the bits of the JS value.
struct alignas(16) Slot {
    uint64_t lo = 0;
    uint64_t hi = 0;

    static Slot fromI32(int32_t v) { return {static_cast<uint32_t>(v), 0}; }
    static Slot fromI64(int64_t v) { return {static_cast<uint64_t>(v), 0}; }
    static Slot fromF32(float v) { return {std::bit_cast<uint32_t>(v), 0}; }
    static Slot fromF64(double v) { return {std::bit_cast<uint64_t>(v), 0}; }
    static Slot fromV128(const V128& v) {
        Slot s;
        std::memcpy(&s, v.data(), 16);
        return s;
    }
    static Slot fromBits(uint64_t bits) { return {bits, 0}; }

    int32_t i32() const { return static_cast<int32_t>(static_cast<uint32_t>(lo)); }
    int64_t i64() const { return static_cast<int64_t>(lo); }
    float f32() const { return std::bit_cast<float>(static_cast<uint32_t>(lo)); }
    double f64() const { return std::bit_cast<double>(lo); }
    V128 v128() const {
        V128 v;
        std::memcpy(v.data(), this, 16);
        return v;
    }
};
static_assert(sizeof(Slot) == 16);

// A null of the extern and any families is JS null; a null exnref is the hole,
// which no JS code can throw.
inline constexpr uint64_t kNullExternBits = 0xFFFF000000000002ull;
inline constexpr uint64_t kNullExnBits = 0xFFFF000000000007ull;

constexpr uint64_t nullRefBits(ValType t) {
    switch (familyOf(t)) {
        case RefFamily::Extern:
        case RefFamily::Any: return kNullExternBits;
        case RefFamily::Exn: return kNullExnBits;
        default: return 0;
    }
}
// Whether values of the type are JS values the collector must see: every
// reference but a function's.
constexpr bool isTaggedType(ValType t) { return isRefType(t) && !isFuncFamily(t); }

class Entity;
class Instance;
class HostFunction;
struct Signature;

// What one thread's compiled code passes values through. Nothing in it lives
// across a call or an allocation.
struct ThreadContext {
    Slot results[kMaxResults];
    // A pending tail call: a function ending in one leaves the callee and its
    // arguments here and returns, and its caller's wrapper calls `tailThunk`.
    Slot tailArgs[kMaxParams];
    uint64_t tailThunk = 0;
    uint64_t tailCode = 0;
    uint64_t tailInstance = 0;
    uint64_t reserved = 0;
};

// A function reference's target. It is owned by the Instance that defines it
// or by a HostFunction, and never moves.
struct Func {
    uint32_t typeId = 0;  // of its declared type (type_registry.h)
    uint32_t index = 0;   // in the defining module's function index space
    void* instance = nullptr;
    const void* code = nullptr;
    // The entry for a caller that serves pending tail calls itself: `code`,
    // except for a function that makes tail calls.
    const void* tailCode = nullptr;
    Entity* owner = nullptr;
    const Signature* signature = nullptr;
    // The JS function object standing for it, or undefined (runtime.h,
    // setFuncWrapper).
    mutable uint64_t wrapper = 0xFFFF000000000003ull;
};

struct MemoryData {
    // Fixed for the memory's life: growth commits more of one reservation.
    uint8_t* base = nullptr;
    uint64_t bytes = 0;  // unshared memories
    // A shared memory's length, which another thread may grow.
    std::atomic<uint32_t>* sharedBytes = nullptr;
};

struct TableData {
    uint64_t* elements = nullptr;
    uint64_t size = 0;
};

// The head of an instance's data. Arrays follow it at the module's
// InstanceLayout.
struct InstanceData {
    ThreadContext* ctx = nullptr;
    Instance* self = nullptr;
    // Of memory 0.
    MemoryData* memory = nullptr;
    uint8_t* memoryBase = nullptr;
};

// What Func::instance names for a host function.
struct HostInstance {
    ThreadContext* ctx = nullptr;
    HostFunction* self = nullptr;
};
static_assert(offsetof(HostInstance, ctx) == offsetof(InstanceData, ctx));

// Byte offsets of an instance's arrays from its InstanceData.
struct InstanceLayout {
    uint32_t memories = 0;         // MemoryData*, one per memory
    uint32_t tables = 0;           // TableData*, one per table
    uint32_t functions = 0;        // const Func*, null for one no reference names
    uint32_t tags = 0;             // TagObject*, one per tag
    uint32_t importedGlobals = 0;  // Slot*, one per imported global
    uint32_t globals = 0;          // Slot, one per defined global
    uint32_t size = 0;

    static InstanceLayout of(const Module& module);
};

enum class Trap : uint32_t {
    Unreachable,
    MemoryOutOfBounds,
    UnalignedAccess,
    DivideByZero,
    DivideUnrepresentable,
    RemainderByZero,
    FloatUnrepresentable,
    TableOutOfBounds,
    SignatureMismatch,
    DataSegmentOutOfBounds,
    ElementSegmentOutOfBounds,
    RethrowNull,
    WaitNotAllowed,
    NullReference,
    IllegalCast,
    ArrayOutOfBounds,
    ArrayTooLarge,
};
inline constexpr uint32_t kTrapCount = 17;

// V8's message for the trap.
const char* trapMessage(Trap trap);

}  // namespace bronze::wasm
