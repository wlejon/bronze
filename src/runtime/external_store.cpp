// External ArrayBuffer storage — the header carries the contract; this is the
// machinery, moved here from embed so that a native's transferred buffer
// (bronze_native_buffer_wrap) and a host's createExternalArrayBuffer are one
// registry with one refcount rule.

#include "runtime/external_store.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/native_handle.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/typed_array.h"

namespace bronze::runtime {

namespace {

// External bytes are memory the collector does not see: a buffer's header is
// a few words of heap, its block can be 100 MB, and the block is freed only
// when a collection finds the header dead. A thread that allocates little on
// the heap (a Worker decoding images it transfers on) would never collect,
// and keep every block it was ever handed. So the blocks count, per thread:
// once the bytes a thread made since its last request pass the larger of
// kExternalMinBytes and what that thread had live before them (the trigger
// doubling with its live set), a full collection of its heap is requested,
// which its next allocation runs.
//
// Per thread, because only that thread's collection frees what it made: a
// process-wide total lets two Workers' garbage hold each other's trigger off
// for good (each one's new bytes never pass everything live). A block is
// debited to the thread that made it whichever thread frees it (a Worker's
// pixels transferred to the page), through the counter the store carries,
// which outlives its thread.
constexpr uint64_t kExternalMinBytes = 64ull << 20;

struct ExternalCounter {
    std::atomic<uint64_t> live{0};
};

thread_local std::shared_ptr<ExternalCounter> t_externalCounter = std::make_shared<ExternalCounter>();
thread_local uint64_t t_externalSinceRequest = 0;
// An embedder that collects between frames takes the ask (embed_gc.h
// deferExternalPressure): it is noted here, and made only if still untaken
// when the next one comes due.
thread_local bool t_externalDeferred = false;
thread_local bool t_externalPending = false;

void noteExternalAdded(Heap& heap, uint64_t bytes) {
    const uint64_t live = t_externalCounter->live.fetch_add(bytes, std::memory_order_relaxed) + bytes;
    t_externalSinceRequest += bytes;
    const uint64_t before = live > t_externalSinceRequest ? live - t_externalSinceRequest : 0;
    if (t_externalSinceRequest > std::max(kExternalMinBytes, before)) {
        t_externalSinceRequest = 0;
        if (t_externalDeferred && !t_externalPending) {
            t_externalPending = true;
            return;
        }
        t_externalPending = false;
        heap.gc().request_collection(brass::gc::CollectionKind::Full);
    }
}

// Clamped at zero: a host's adjustExternalMemory removal may come on a thread
// other than the one that added it.
void noteExternalRemoved(ExternalCounter& counter, uint64_t bytes) {
    uint64_t cur = counter.live.load(std::memory_order_relaxed);
    while (!counter.live.compare_exchange_weak(cur, cur > bytes ? cur - bytes : 0,
                                               std::memory_order_relaxed)) {
    }
}

struct ExternalStore {
    std::atomic<uint32_t> refs;
    uint8_t* bytes;
    void (*deleter)(void* user, uint8_t* bytes);
    void* user;
    uint32_t length;  // the block's bytes, for the pressure above
    std::shared_ptr<ExternalCounter> owner = t_externalCounter;  // the making thread's
};

void noteNewStore(Heap& heap, const ExternalStore* store) { noteExternalAdded(heap, store->length); }

void noteStoreFreed(const ExternalStore* store) { noteExternalRemoved(*store->owner, store->length); }

// Process-wide bytes-address -> store registry (mutex-protected) so a store
// created on one thread (e.g. a Worker) and released on another (the Page)
// always erases its entry atomically when the final reference drops, never
// leaving a dangling pointer in another thread's map.
struct ExternalStoreRegistry {
    std::mutex mu;
    std::unordered_map<uint64_t, ExternalStore*> stores;
};

ExternalStoreRegistry& externalStoreRegistry() {
    static auto* reg = new ExternalStoreRegistry();
    return *reg;
}

void freeMallocStore(void* user, uint8_t* bytes) {
    (void)user;
    std::free(bytes);
}

// The buffer's own reference, dropped when the collector proves the header
// dead. For a host's block it is Deferred, so the host's deleter runs at the
// drainFinalizers checkpoint and never mid-collection. A block of our own is
// only std::free'd, so it goes in the sweep: that checkpoint is between turns,
// and one long loop that makes and drops arrays would otherwise keep every
// block until it ended, however often it collected.
void dropBufferRef(void* store) { rtReleaseExternalStore(store); }

ArrayBufferHeader* bufferBehind(Value v) {
    if (!v.isObject()) return nullptr;
    auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags == HeapKind::ArrayBuffer) return reinterpret_cast<ArrayBufferHeader*>(hdr);
    if (hdr->flags == HeapKind::TypedArray) {
        return reinterpret_cast<TypedArrayHeader*>(hdr)->buffer.asObject<ArrayBufferHeader>();
    }
    return nullptr;
}

}  // namespace

void rtRetainExternalStore(void* store) {
    if (store) static_cast<ExternalStore*>(store)->refs.fetch_add(1, std::memory_order_relaxed);
}

void rtReleaseExternalStore(void* store) {
    if (!store) return;
    auto* s = static_cast<ExternalStore*>(store);
    bool shouldFree = false;
    {
        auto& reg = externalStoreRegistry();
        std::lock_guard<std::mutex> lock(reg.mu);
        if (s->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            auto it = reg.stores.find(reinterpret_cast<uint64_t>(s->bytes));
            if (it != reg.stores.end() && it->second == s) reg.stores.erase(it);
            shouldFree = true;
        }
    }
    if (shouldFree) {
        noteStoreFreed(s);
        if (s->deleter) s->deleter(s->user, s->bytes);
        delete s;
    }
}

ExternalWindow rtExternalizeArrayBuffer(Value bufferOrView) {
    ArrayBufferHeader* buf = bufferBehind(bufferOrView);
    if (!buf || buf->isDetached() || buf->isShared()) return {};

    // The BUFFER is what externalizes; the answered window is the view's own,
    // so two views over one buffer cross as two windows on one store.
    uint32_t winOff = 0;
    uint32_t winLen = buf->byteLength;
    if (bufferOrView.asObject<HeapObjectHeader>()->flags == HeapKind::TypedArray) {
        auto* view =
            reinterpret_cast<TypedArrayHeader*>(bufferOrView.asObject<HeapObjectHeader>());
        winOff = view->byteOffset;
        winLen = view->byteLength();
    }

    ExternalStore* store = nullptr;
    if (buf->externalPtrBits) {
        auto& reg = externalStoreRegistry();
        std::lock_guard<std::mutex> lock(reg.mu);
        auto it = reg.stores.find(buf->externalPtrBits);
        if (it == reg.stores.end()) return {};
        store = it->second;
        rtRetainExternalStore(store);
    } else {
        // Migrate the whole RESERVATION, not just the live window, so a
        // resizable buffer's later grow finds its zeroed bytes exactly where
        // the inline layout had them and `resize` keeps working unchanged.
        const uint32_t capacity = buf->maxByteLength;
        auto* bytes = static_cast<uint8_t*>(std::malloc(capacity ? capacity : 1));
        if (!bytes) return {};
        std::memcpy(bytes, buf->data(), capacity);
        store = new ExternalStore{{2}, bytes, freeMallocStore, nullptr, capacity};
        {
            auto& reg = externalStoreRegistry();
            std::lock_guard<std::mutex> lock(reg.mu);
            reg.stores.emplace(reinterpret_cast<uint64_t>(bytes), store);
        }
        buf->externalPtrBits = reinterpret_cast<uint64_t>(bytes);
        // No bronze allocation between reading the header's address and the
        // registration — malloc is the host's heap, not this one.
        rtRegisterHeapFinalizer(&buf->object.header, store, dropBufferRef, Finalize::InSweep);
        {
            ShadowStackFrame frame;
            Rooted<Value> bufRoot(Value::fromObject(buf));
            closeOrReopenViews(rtHeap(), bufRoot);
        }
        noteNewStore(rtHeap(), store);
    }
    return {store->bytes + winOff, winLen, store};
}

Value rtCreateExternalArrayBuffer(uint8_t* bytes, uint32_t byteLength,
                                  void (*deleter)(void* user, uint8_t* bytes), void* user) {
    ShadowStackFrame frame;
    if (!bytes) {
        return rtThrowTypeError("createExternalArrayBuffer: null byte store");
    }
    if (byteLength > kMaxByteLength) {
        return rtThrowRangeError("ArrayBuffer: byte length exceeds maximum supported size");
    }
    // Allocate the header BEFORE claiming/registering the store so an OOM
    // throw cannot leak a refcount or orphan the caller's bytes.
    ArrayBufferHeader* buf =
        ArrayBufferHeader::createExternal(rtHeap(), rtArrayBufferInstanceShape(), byteLength);
    buf->externalPtrBits = reinterpret_cast<uint64_t>(bytes);
    Rooted<Value> bufRoot{Value::fromObject(buf)};

    ExternalStore* store = nullptr;
    bool fresh = false;
    bool runRedundantDeleter = false;
    {
        auto& reg = externalStoreRegistry();
        std::lock_guard<std::mutex> lock(reg.mu);
        if (auto it = reg.stores.find(reinterpret_cast<uint64_t>(bytes));
            it != reg.stores.end()) {
            store = it->second;
            rtRetainExternalStore(store);
            runRedundantDeleter = (deleter != nullptr);
        } else {
            store = new ExternalStore{{1}, bytes, deleter, user, byteLength};
            reg.stores.emplace(reinterpret_cast<uint64_t>(bytes), store);
            fresh = true;
        }
    }
    if (runRedundantDeleter) deleter(user, bytes);
    buf = bufRoot.get().asObject<ArrayBufferHeader>();
    rtRegisterHeapFinalizer(&buf->object.header, store, dropBufferRef, Finalize::Deferred);
    if (fresh) noteNewStore(rtHeap(), store);
    return bufRoot.get();
}

void rtAttachNewExternalStore(Heap& heap, ArrayBufferHeader* buf, uint8_t* bytes, uint32_t byteLength) {
    auto* store = new ExternalStore{{1}, bytes, freeMallocStore, nullptr, byteLength};
    {
        auto& reg = externalStoreRegistry();
        std::lock_guard<std::mutex> lock(reg.mu);
        reg.stores.emplace(reinterpret_cast<uint64_t>(bytes), store);
    }
    buf->externalPtrBits = reinterpret_cast<uint64_t>(bytes);
    rtRegisterHeapFinalizer(heap, &buf->object.header, store, dropBufferRef, Finalize::InSweep);
    noteNewStore(heap, store);
}

void rtReleaseHeapExternalStores(Heap& heap) {
    // Gathered first: a deleter is the host's, and may do anything.
    std::vector<void*> stores;
    heap.gc().visit_finalizers(
        [](void* context, void (*)(void*, void*), void* data, void* dtor) {
            // (The destructor travels as the second word: native_handle.cpp registerFinalizer.)
            if (dtor == reinterpret_cast<void*>(&dropBufferRef)) static_cast<std::vector<void*>*>(context)->push_back(data);
        },
        &stores);
    for (void* store : stores) rtReleaseExternalStore(store);
}

void rtAdjustExternalMemory(int64_t delta) noexcept {
    if (delta > 0) {
        noteExternalAdded(rtHeap(), static_cast<uint64_t>(delta));
    } else if (delta < 0) {
        const uint64_t mag = uint64_t{0} - static_cast<uint64_t>(delta);
        noteExternalRemoved(*t_externalCounter, mag);
    }
}

size_t rtExternalStoreCount() noexcept {
    auto& reg = externalStoreRegistry();
    std::lock_guard<std::mutex> lock(reg.mu);
    return reg.stores.size();
}

void rtDeferExternalPressure(bool defer) noexcept {
    t_externalDeferred = defer;
    if (!defer) t_externalPending = false;
}

bool rtTakeExternalPressure() noexcept {
    const bool pending = t_externalPending;
    t_externalPending = false;
    return pending;
}

}  // namespace bronze::runtime
