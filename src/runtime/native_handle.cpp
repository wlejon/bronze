// The handle cells and the destructors they owe, registered as the
// collector's finalizers. Here rather than in embed_handle.cpp because
// generated code makes handles of its own (native_registry.cpp); the
// Persistent and HandleScope registries live there, because nothing below
// embed makes one.

#include "runtime/native_handle.h"

#include "runtime/host_property_watch.h"

#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "abi/bronze_abi_handle.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/realm.h"
#include "runtime/tls_block.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"

namespace bronze::runtime {

namespace {

// Deferred destructors between the collection that queued them and the drain
// that runs them. Plain host pointers only — nothing here is a GC value, so
// the queue needs no rooting and survives any number of collections between
// checkpoints.
struct PendingFinalizer {
    void* data;
    HandleDestructor dtor;
};
const std::thread::id g_finMainThreadId = std::this_thread::get_id();
thread_local bool g_finalizersGone = false;
thread_local bool g_drainingFinalizers = false;

struct FinalizerTls {
    std::vector<PendingFinalizer> pending;
    ~FinalizerTls() {
        if (std::this_thread::get_id() != g_finMainThreadId && !g_drainingFinalizers) {
            g_drainingFinalizers = true;
            while (!pending.empty()) {
                std::vector<PendingFinalizer> batch;
                batch.swap(pending);
                for (size_t i = 0; i < batch.size(); ++i) {
                    batch[i].dtor(batch[i].data);
                }
            }
            g_drainingFinalizers = false;
        }
        g_finalizersGone = true;
    }
};
thread_local FinalizerTls g_finalizerTls;

// The bare handle cells' own root shape. Null prototype on purpose, like the
// namespace objects' root shapes: a bare handle shares no transition tree
// with `{}` literals, and a chain walk over one ends immediately — until a
// host gives it a prototype, which is in-contract (see rtHandleData).
// Creation-time only: the brand does NOT live here, precisely because a
// prototype swap re-roots the shape.
thread_local Shape* g_handleShape = nullptr;

// The brand rtHandleData checks, stored in the cell itself (internal slot 2)
// so no shape operation can detach it: `Object.setPrototypeOf` converts the
// cell to dictionary mode and repoints its shape root, which is exactly what
// a shape-root brand would not survive. Top 16 bits zero, so the collector's
// payload scan reads it as a non-pointer, like the pointers beside it.
// Unforgeable in practice: internal slots are unreachable from JS, and no
// other internal-slot creator in the runtime writes this word.
constexpr uint64_t kHandleBrandBits = BRONZE_ABI_HANDLE_BRAND_BITS;
constexpr uint32_t kHandleSlotCount = BRONZE_ABI_HANDLE_SLOT_COUNT;
constexpr uint32_t kSlotData = 0;
static_assert(kSlotData == kHandleDataSlot);
constexpr uint32_t kSlotDestructor = 1;
constexpr uint32_t kSlotBrand = 2;
constexpr uint32_t kSlotClassTag = 3;
// The realm the handle was made in (Realm::slot), raw bits of a small
// integer: a host keeping several realms on a thread (one per app) refuses a
// handle of one realm in another at unwrap, beside the brand check.
constexpr uint32_t kSlotRealm = 4;
// Set in the class-tag word when it holds a host brand (rtMakeBrandedHandle)
// rather than a native class tag. Both are pointers to objects of at least
// 2-byte alignment, so bit 0 is free in either.
constexpr uint64_t kHostBrandBit = BRONZE_ABI_HOST_BRAND_BIT;
// Distinguishes opaque `embed::makeBrandedHandle` tags from `embed::HostClass*`
// tags while keeping `HostClass* | kHostBrandBit` identical for JIT fast-path
// checks. A low alignment bit, not a high address bit: bit 47 is a real
// address bit on Linux aarch64 (48-bit user space; PIE images load at
// 0xaaaa..., shared libraries at 0xffff...), so a brand living there would be
// refused. Brands are therefore at least 4-byte aligned (a HostClass is 8).
constexpr uint64_t kOpaqueBrandBit = uint64_t{1} << 1;
constexpr uint64_t kBrandBitsMask = kHostBrandBit | kOpaqueBrandBit;
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES + kHandleSlotCount * sizeof(uint64_t) == BRONZE_ABI_HANDLE_SIZE_BYTES);
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES + kSlotData * sizeof(uint64_t) == BRONZE_ABI_HANDLE_DATA_OFF);
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES + kSlotDestructor * sizeof(uint64_t) == BRONZE_ABI_HANDLE_DTOR_OFF);
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES + kSlotBrand * sizeof(uint64_t) == BRONZE_ABI_HANDLE_BRAND_MAGIC_OFF);
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES + kSlotClassTag * sizeof(uint64_t) == BRONZE_ABI_HANDLE_CLASS_TAG_OFF);
static_assert(BRONZE_ABI_PLAIN_OBJECT_BYTES + kSlotRealm * sizeof(uint64_t) == BRONZE_ABI_HANDLE_REALM_SLOT_OFF);

// The collector's finalizers for a dead cell, one per `Finalize` mode: the
// collector holds the (data, destructor) pair itself (its two-word
// add_finalizer), so registering a cell allocates nothing beyond the
// collector's own list. The destructor gets the pointer registered with the
// cell, never one read out of the dead payload. The destructor travels as a
// data pointer, which every platform bronze targets round-trips exactly.
void runInSweep(void* data, void* dtor) {
    reinterpret_cast<HandleDestructor>(dtor)(data);
}

void runDeferred(void* data, void* dtor) {
    // Queued for the drain. Only the host pair survives, which is what
    // licenses the destructor to do anything it likes later.
    if (g_finalizersGone) {
        reinterpret_cast<HandleDestructor>(dtor)(data);
        return;
    }
    g_finalizerTls.pending.push_back({data, reinterpret_cast<HandleDestructor>(dtor)});
}

void registerFinalizer(Heap& heap, HeapObjectHeader* cell, void* data, HandleDestructor dtor,
                       Finalize when) {
    heap.gc().add_finalizer(reinterpret_cast<uintptr_t>(cell),
                            when == Finalize::InSweep ? &runInSweep : &runDeferred, data,
                            reinterpret_cast<void*>(dtor));
}

void registerFinalizer(HeapObjectHeader* cell, void* data, HandleDestructor dtor, Finalize when) {
    registerFinalizer(rtHeap(), cell, data, dtor, when);
}

// A host pointer stored raw in an internal slot must never look like a heap
// reference to the collector. It cannot: only the pointer tags (top 16 bits)
// are reference tags, and a user-space pointer's top 16 bits are zero, which
// reads as a small double. The check makes the assumption loud instead of
// latent.
uint64_t pointerBits(const void* p, const char* what) {
    auto bits = reinterpret_cast<uint64_t>(p);
    if (bits > kPayloadMask) {
        fatal((std::string("native handle: a ") + what +
               " pointer above 2^48, which the value model cannot carry raw")
                  .c_str());
    }
    return bits;
}

}  // namespace

Value rtMakeHandle(void* data, HandleDestructor dtor, Finalize when, Value prototype,
                   const void* classTag) {
    ShadowStackFrame frame;
    Shape* shape = nullptr;
    if (prototype.isObject()) {
        // The prototype must be a plain object, for Object.create's reason: a
        // walk that misses on the instance steps INTO this value expecting a
        // shape to look through, and only a plain object carries one.
        if (prototype.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
            fatal("native handle: a handle's prototype must be a plain object");
        }
        // The memoized per-prototype root shape Object.create hands out — so
        // every handle of one class shares a transition tree and the inline
        // caches that come with it, which is the point of being born on the
        // prototype instead of setPrototypeOf'd onto it (that route is
        // dictionary mode forever).
        shape = rtDefaultRootShapeForPrototype(prototype);
    } else {
        if (!g_handleShape) g_handleShape = rtNewRootShape(Value::fromNull());
        shape = g_handleShape;
    }
    // NOTHING between the shape choice and the create below allocates: the
    // shape's prototype slot is forwarded by the root-shape registry, so it
    // alone survives whatever the create does.
    ObjectHeader* cell =
        ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(), shape, kHandleSlotCount);
    cell->setInternalSlot(kSlotData, Value::fromRawBits(pointerBits(data, "handle data")));
    cell->setInternalSlot(kSlotDestructor,
                          Value::fromRawBits(pointerBits(reinterpret_cast<void*>(dtor),
                                                         "handle destructor")));
    cell->setInternalSlot(kSlotBrand, Value::fromRawBits(kHandleBrandBits));
    cell->setInternalSlot(kSlotClassTag, Value::fromRawBits(pointerBits(classTag, "class tag")));
    cell->setInternalSlot(kSlotRealm, Value::fromRawBits(rtCurrentRealmSlot()));
    // No allocation between the create above and this registration, so `cell`
    // is the address the collector knows the object by.
    if (dtor) registerFinalizer(&cell->header, data, dtor, when);
    return Value::fromObject(cell);
}

namespace {

ObjectHeader* handleCell(Value handle) {
    if (!handle.isObject()) return nullptr;
    auto* hdr = handle.asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::Plain) return nullptr;
    auto* obj = reinterpret_cast<ObjectHeader*>(hdr);
    // The brand is the slot count plus the brand word — deliberately NOT the
    // shape root (the iterator objects' pattern), because a handle's shape is
    // mutable in-contract. The internal slots it cannot touch: they live past
    // the inline property slots, and property storage grows into the overflow
    // block, never over them.
    if (obj->internalSlotCount() != kHandleSlotCount ||
        obj->internalSlot(kSlotBrand).rawBits() != kHandleBrandBits) {
        return nullptr;
    }
    return obj;
}

}  // namespace

void* rtHandleDataAnyRealm(Value handle) {
    ObjectHeader* obj = handleCell(handle);
    if (!obj) return nullptr;
    return reinterpret_cast<void*>(static_cast<uintptr_t>(obj->internalSlot(kSlotData).rawBits()));
}

uint32_t rtHandleRealmSlot(Value handle) {
    ObjectHeader* obj = handleCell(handle);
    if (!obj) return 0;
    return static_cast<uint32_t>(obj->internalSlot(kSlotRealm).rawBits());
}

bool rtHandleForeign(Value handle) {
    if (!handleCell(handle)) return false;
    return !rtRealmSlotInCurrentGroup(rtHandleRealmSlot(handle));
}

namespace {

// The data pointer of handle cell `obj`, or nullptr when another app's realm
// made it.
void* cellDataInThisRealm(ObjectHeader* obj) {
    // Another app's handle is not this realm's to use: what one app made (a
    // DOM node, a canvas, a scene) never reaches into another's natives. A
    // realm of the same ownership group (the app's own frames) is the app.
    //
    // The current realm is read from the TLS block's copy (realm_slot), the
    // word a call from compiled code trusts for the same question, rather
    // than from the realm stack: this runs for every handle a host binding
    // unwraps (bro's WebGL natives, ~7 a draw), and the stack read was an
    // out-of-line call each time.
    const auto owner = static_cast<uint32_t>(obj->internalSlot(kSlotRealm).rawBits());
    if (owner != 0 && owner != static_cast<uint32_t>(rtTls()->realm_slot) &&
        !rtRealmSlotInCurrentGroup(owner)) {
        return nullptr;
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(obj->internalSlot(kSlotData).rawBits()));
}

}  // namespace

void* rtHandleData(Value handle) {
    ObjectHeader* obj = handleCell(handle);
    if (!obj) return nullptr;
    return cellDataInThisRealm(obj);
}

void* rtHandleDataAndBrand(Value handle, const void** brand, bool requireHostClass) {
    *brand = nullptr;
    ObjectHeader* obj = handleCell(handle);
    if (!obj) return nullptr;
    void* data = cellDataInThisRealm(obj);
    if (!data) return nullptr;
    const uint64_t tag = obj->internalSlot(kSlotClassTag).rawBits();
    if (tag & kHostBrandBit) {
        if (requireHostClass && (tag & kOpaqueBrandBit)) return nullptr;
        *brand = reinterpret_cast<const void*>(static_cast<uintptr_t>(tag & ~kBrandBitsMask));
    }
    return data;
}

std::atomic<HostPropertyWatch> g_hostPropertyWatch{nullptr};

bool rtIsHandle(Value handle) { return handleCell(handle) != nullptr; }

const void* rtHandleClassTag(Value handle) {
    ObjectHeader* obj = handleCell(handle);
    if (!obj) return nullptr;
    const uint64_t tag = obj->internalSlot(kSlotClassTag).rawBits();
    if (tag & kHostBrandBit) return nullptr;
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(tag));
}

Value rtMakeBrandedHandle(void* data, HandleDestructor dtor, Finalize when, Value prototype,
                          const void* brand, bool opaqueBrand) {
    const auto bits = reinterpret_cast<uintptr_t>(brand);
    if (bits == 0 || (bits & kBrandBitsMask) != 0) {
        fatal("native handle: a host brand must be a non-null pointer to a 4-byte-aligned object");
    }
    const uint64_t tagged = static_cast<uint64_t>(bits) | kHostBrandBit | (opaqueBrand ? kOpaqueBrandBit : 0ULL);
    return rtMakeHandle(data, dtor, when, prototype, reinterpret_cast<const void*>(static_cast<uintptr_t>(tagged)));
}

const void* rtHandleBrand(Value handle) {
    ObjectHeader* obj = handleCell(handle);
    if (!obj) return nullptr;
    const uint64_t tag = obj->internalSlot(kSlotClassTag).rawBits();
    if ((tag & kHostBrandBit) == 0) return nullptr;
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(tag & ~kBrandBitsMask));
}

void rtRegisterHeapFinalizer(Heap& heap, HeapObjectHeader* cell, void* data,
                             HandleDestructor dtor, Finalize when) {
    registerFinalizer(heap, cell, data, dtor, when);
}

void rtRegisterHeapFinalizer(HeapObjectHeader* cell, void* data, HandleDestructor dtor,
                             Finalize when) {
    registerFinalizer(cell, data, dtor, when);
}

void rtDrainFinalizers() {
    // Reentrancy is absorbed, not recursed: a Deferred destructor may
    // allocate, collect, and thereby queue more, and it may itself reach
    // drainMicrotasks — the inner drain returns and the loop below, draining
    // by swap, picks up whatever got appended.
    if (g_finalizersGone || g_drainingFinalizers) return;
    g_drainingFinalizers = true;
    struct Guard {
        ~Guard() { g_drainingFinalizers = false; }
    } guard;
    while (!g_finalizerTls.pending.empty()) {
        std::vector<PendingFinalizer> batch;
        batch.swap(g_finalizerTls.pending);
        for (size_t i = 0; i < batch.size(); ++i) {
            batch[i].dtor(batch[i].data);
        }
    }
}

bool rtFinalizersPending() { return !g_finalizersGone && !g_finalizerTls.pending.empty(); }

}  // namespace bronze::runtime
