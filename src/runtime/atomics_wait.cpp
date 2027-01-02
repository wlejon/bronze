#include "runtime/atomics_wait.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "runtime/bigint.h"
#include "runtime/builtin_typed_array_internal.h"
#include "runtime/compartment.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/host_interrupt.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shared_store.h"
#include "runtime/typed_array.h"

namespace bronze::runtime {

namespace {

using Clock = std::chrono::steady_clock;

template <typename T>
bool isAligned(const void* ptr) noexcept {
    return (reinterpret_cast<uintptr_t>(ptr) % std::atomic_ref<T>::required_alignment) == 0;
}

std::mutex& fallbackAtomicMutex() {
    static auto* mu = new std::mutex();
    return *mu;
}

int32_t toInt32(Value v) {
    const double n = rtToNumber(v);
    if (!std::isfinite(n) || n == 0.0) return 0;
    constexpr double kTwo32 = 4294967296.0;
    constexpr double kTwo31 = 2147483648.0;
    double m = std::fmod(std::trunc(n), kTwo32);
    if (m < 0.0) m += kTwo32;
    if (m >= kTwo31) return static_cast<int32_t>(static_cast<int64_t>(m - kTwo32));
    return static_cast<int32_t>(static_cast<uint32_t>(m));
}

bool parseTimeout(Value v, bool& hasDeadline, double& timeoutMs) {
    const double q = rtToNumber(v);
    if (std::isnan(q)) {
        hasDeadline = false;
        timeoutMs = 0.0;
        return true;
    }
    const double t = q <= 0.0 ? 0.0 : q;
    if (!std::isfinite(t) || t > 1e12) {
        hasDeadline = false;
        timeoutMs = 0.0;
        return true;
    }
    hasDeadline = true;
    timeoutMs = t;
    return true;
}

uint64_t maskWidth(uint32_t width) noexcept {
    return width == 8 ? ~uint64_t{0} : ((uint64_t{1} << (width * 8)) - 1);
}

enum class WaiterKind : uint8_t { Sync, Async };

struct AsyncWakeHandle {
    std::mutex mu;
    AtomicsWaitWakeFn fn = nullptr;
    void* arg = nullptr;
    bool active = false;
};

struct WaiterNode {
    WaiterKind kind = WaiterKind::Sync;
    const void* addr = nullptr;
    SharedBufferBlock* block = nullptr;
    std::atomic<bool> notified{false};
    bool removed = false;
    std::condition_variable cv;
    std::shared_ptr<AsyncWakeHandle> wake;
    bool hasDeadline = false;
    Clock::time_point deadline{};

    ~WaiterNode() {
        if (block) rtReleaseSharedStore(block);
    }
};

struct WaitTable {
    std::mutex mu;
    std::unordered_map<const void*, std::deque<std::shared_ptr<WaiterNode>>> queues;
};

WaitTable& waitTable() {
    static auto* table = new WaitTable();
    return *table;
}

void removeWaiterLocked(WaitTable& wt, const std::shared_ptr<WaiterNode>& node) {
    if (node->removed) return;
    node->removed = true;
    auto it = wt.queues.find(node->addr);
    if (it == wt.queues.end()) return;
    auto& q = it->second;
    for (auto qit = q.begin(); qit != q.end(); ++qit) {
        if (*qit == node) {
            q.erase(qit);
            break;
        }
    }
    if (q.empty()) wt.queues.erase(it);
}

struct AsyncEntry {
    Value promise = Value::fromUndefined();
    std::shared_ptr<WaiterNode> node;
};

struct AsyncWaiterTls {
    std::vector<AsyncEntry> waiters;
    std::vector<std::pair<Value, bool>> settling;
    std::shared_ptr<AsyncWakeHandle> wake;
    bool rootsRegistered = false;
    bool destroyed = false;

    void clear() noexcept {
        if (destroyed) return;
        // Deactivate under the handle's own lock before letting go of it: a
        // pending waiter holds its own reference, and an Atomics.notify on
        // another thread that already popped that waiter calls fn under this
        // lock. Clearing `active` here waits out a call in flight and makes
        // any later one a no-op, so fn never runs into a thread that is gone.
        if (wake) {
            std::lock_guard<std::mutex> lock(wake->mu);
            wake->active = false;
            wake->fn = nullptr;
            wake->arg = nullptr;
        }
        wake.reset();
        settling.clear();
        if (waiters.empty()) return;
        WaitTable& wt = waitTable();
        std::lock_guard<std::mutex> lock(wt.mu);
        for (const AsyncEntry& entry : waiters) {
            removeWaiterLocked(wt, entry.node);
        }
        waiters.clear();
    }
    ~AsyncWaiterTls() {
        clear();
        destroyed = true;
    }
};

thread_local AsyncWaiterTls t_asyncTls;
#define t_asyncWaiters (t_asyncTls.waiters)
#define t_settlingWaiters (t_asyncTls.settling)
#define t_asyncWake (t_asyncTls.wake)
#define t_asyncRootsRegistered (t_asyncTls.rootsRegistered)

void ensureAsyncWaiterRoots() {
    if (t_asyncRootsRegistered) return;
    t_asyncRootsRegistered = true;
    rtHeap().add_root_source([](const Heap::RootVisitor& visit) {
        if (t_asyncTls.destroyed) return;
        for (AsyncEntry& entry : t_asyncWaiters) visit(entry.promise);
        for (auto& s : t_settlingWaiters) visit(s.first);
    });
}

struct SharedBlockRetainer {
    SharedBufferBlock* block = nullptr;
    ~SharedBlockRetainer() { rtReleaseSharedStore(block); }
};

void syncGrowableSharedLength(ArrayBufferHeader* buf, uint64_t bytesAddr) {
    if (!buf->isResizable()) return;
    if (SharedBufferBlock* block = rtFindSharedStore(bytesAddr)) {
        const uint32_t len = block->byteLength.load(std::memory_order_acquire);
        rtReleaseSharedStore(block);
        if (len != buf->byteLength) {
            buf->byteLength = len;
            Rooted<Value> bufRoot{Value::fromObject(buf)};
            closeOrReopenViews(rtHeap(), bufRoot);
        }
    }
}

struct WaitTarget {
    bool isBigInt = false;
    uint32_t index = 0;
    int64_t expected = 0;
    bool hasDeadline = false;
    double timeoutMs = 0.0;
};

bool validateWaitable(const char* method, Rooted<Value>& view, Value indexVal, Value expectedVal,
                      Value timeoutVal, bool requireShared, bool withValueAndTimeout, WaitTarget& out) {
    if (!typed_array_internal::isTypedArray(view.get())) {
        rtThrowTypeError(std::string("Atomics.") + method +
                         " called on a value that is not a waitable typed array");
        return false;
    }
    auto* ta = view.get().asObject<TypedArrayHeader>();
    const ElementKind ek = ta->elementKind();
    if (ek != ElementKind::Int32 && ek != ElementKind::BigInt64) {
        rtThrowTypeError(std::string("Atomics.") + method + " requires an Int32Array or BigInt64Array");
        return false;
    }
    out.isBigInt = (ek == ElementKind::BigInt64);
    if (!ta->buffer.isObject()) {
        rtThrowTypeError("TypedArray has no ArrayBuffer");
        return false;
    }
    auto* buf = ta->buffer.asObject<ArrayBufferHeader>();
    if (requireShared && !buf->isShared()) {
        rtThrowTypeError(std::string("Atomics.") + method + " requires a SharedArrayBuffer");
        return false;
    }
    if (buf->isDetached()) {
        rtThrowTypeError("ArrayBuffer is detached");
        return false;
    }
    if (buf->isShared()) {
        syncGrowableSharedLength(buf, buf->externalPtrBits);
        ta = view.get().asObject<TypedArrayHeader>();
    }
    if (!typed_array_internal::requireTypedArray(view.get(), method, "Atomics.")) return false;
    const uint32_t length = ta->length;  // before the index is converted
    Rooted<Value> indexRoot{indexVal};
    Rooted<Value> expRoot{expectedVal};
    Rooted<Value> timeoutRoot{timeoutVal};
    if (!typed_array_internal::toIndex(indexRoot.get(), "index", 1, out.index)) return false;
    if (out.index >= length) {
        rtThrowRangeError("Invalid atomic access index");
        return false;
    }
    if (withValueAndTimeout) {
        if (out.isBigInt) {
            uint64_t raw = 0;
            if (!rtBigIntToRawBits64(expRoot.get(), raw)) return false;
            out.expected = static_cast<int64_t>(raw);
        } else {
            out.expected = static_cast<int64_t>(toInt32(expRoot.get()));
        }
        if (!parseTimeout(timeoutRoot.get(), out.hasDeadline, out.timeoutMs)) return false;
    }
    return true;
}

Value makeWaitAsyncResult(bool isAsync, Value innerValue) {
    Rooted<Value> valRoot{innerValue};
    Rooted<Value> obj{Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    Rooted<Value> asyncKey{rtMakeString("async")};
    Rooted<Value> asyncVal{Value::fromBool(isAsync)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), asyncKey, asyncVal, nullptr,
                                                /*enumerable=*/true, /*defineOwn=*/true);
    Rooted<Value> valueKey{rtMakeString("value")};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), valueKey, valRoot, nullptr,
                                                /*enumerable=*/true, /*defineOwn=*/true);
    return obj.get();
}

int64_t loadSigned(const void* addr, bool isBigInt) noexcept {
    if (isBigInt) {
        const auto* p = static_cast<const uint8_t*>(addr);
        return static_cast<int64_t>(rtAtomicLoadBytes(p, 8));
    }
    const auto* p = static_cast<const uint8_t*>(addr);
    return static_cast<int64_t>(static_cast<int32_t>(static_cast<uint32_t>(rtAtomicLoadBytes(p, 4))));
}

}  // namespace

template <typename T>
uint64_t atomicLoadTyped(const uint8_t* ptr) noexcept {
    // Apple libc++ rejects std::atomic_ref<const T> in C++20 mode.
    return std::atomic_ref<T>(*const_cast<T*>(reinterpret_cast<const T*>(ptr)))
        .load(std::memory_order_seq_cst);
}

uint64_t rtAtomicLoadBytes(const uint8_t* ptr, uint32_t width) noexcept {
    switch (width) {
        case 1:
            return atomicLoadTyped<uint8_t>(ptr);
        case 2:
            if (isAligned<uint16_t>(ptr)) return atomicLoadTyped<uint16_t>(ptr);
            break;
        case 4:
            if (isAligned<uint32_t>(ptr)) return atomicLoadTyped<uint32_t>(ptr);
            break;
        case 8:
            if (isAligned<uint64_t>(ptr)) return atomicLoadTyped<uint64_t>(ptr);
            break;
        default:
            break;
    }
    std::lock_guard<std::mutex> lock(fallbackAtomicMutex());
    uint64_t bits = 0;
    std::memcpy(&bits, ptr, width);
    return bits;
}

void rtAtomicStoreBytes(uint8_t* ptr, uint32_t width, uint64_t value) noexcept {
    switch (width) {
        case 1:
            std::atomic_ref<uint8_t>(*ptr).store(static_cast<uint8_t>(value), std::memory_order_seq_cst);
            return;
        case 2:
            if (isAligned<uint16_t>(ptr)) {
                std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t*>(ptr))
                    .store(static_cast<uint16_t>(value), std::memory_order_seq_cst);
                return;
            }
            break;
        case 4:
            if (isAligned<uint32_t>(ptr)) {
                std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(ptr))
                    .store(static_cast<uint32_t>(value), std::memory_order_seq_cst);
                return;
            }
            break;
        case 8:
            if (isAligned<uint64_t>(ptr)) {
                std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(ptr))
                    .store(value, std::memory_order_seq_cst);
                return;
            }
            break;
        default:
            break;
    }
    std::lock_guard<std::mutex> lock(fallbackAtomicMutex());
    std::memcpy(ptr, &value, width);
}

namespace {

template <typename T>
uint64_t atomicRmwTyped(T* ptr, int op, uint64_t operand) noexcept {
    std::atomic_ref<T> ref(*ptr);
    const T v = static_cast<T>(operand);
    switch (op) {
        case 0: return ref.fetch_add(v, std::memory_order_seq_cst);
        case 1: return ref.fetch_sub(v, std::memory_order_seq_cst);
        case 2: return ref.fetch_and(v, std::memory_order_seq_cst);
        case 3: return ref.fetch_or(v, std::memory_order_seq_cst);
        case 4: return ref.fetch_xor(v, std::memory_order_seq_cst);
        case 5: return ref.exchange(v, std::memory_order_seq_cst);
        default: return 0;
    }
}

}  // namespace

uint64_t rtAtomicRmwBytes(uint8_t* ptr, uint32_t width, int op, uint64_t operand) noexcept {
    switch (width) {
        case 1:
            return atomicRmwTyped(ptr, op, operand);
        case 2:
            if (isAligned<uint16_t>(ptr)) return atomicRmwTyped(reinterpret_cast<uint16_t*>(ptr), op, operand);
            break;
        case 4:
            if (isAligned<uint32_t>(ptr)) return atomicRmwTyped(reinterpret_cast<uint32_t*>(ptr), op, operand);
            break;
        case 8:
            if (isAligned<uint64_t>(ptr)) return atomicRmwTyped(reinterpret_cast<uint64_t*>(ptr), op, operand);
            break;
        default:
            break;
    }
    std::lock_guard<std::mutex> lock(fallbackAtomicMutex());
    const uint64_t mask = maskWidth(width);
    uint64_t oldBits = 0;
    std::memcpy(&oldBits, ptr, width);
    uint64_t next = oldBits;
    switch (op) {
        case 0: next = (oldBits + operand) & mask; break;
        case 1: next = (oldBits - operand) & mask; break;
        case 2: next = (oldBits & operand) & mask; break;
        case 3: next = (oldBits | operand) & mask; break;
        case 4: next = (oldBits ^ operand) & mask; break;
        case 5: next = operand & mask; break;
        default: break;
    }
    std::memcpy(ptr, &next, width);
    return oldBits;
}

uint64_t rtAtomicCompareExchangeBytes(uint8_t* ptr, uint32_t width, uint64_t expected,
                                      uint64_t replacement) noexcept {
    auto cas = [&](auto* typedPtr) -> uint64_t {
        using T = std::remove_pointer_t<decltype(typedPtr)>;
        T exp = static_cast<T>(expected);
        const T rep = static_cast<T>(replacement);
        std::atomic_ref<T>(*typedPtr).compare_exchange_strong(exp, rep, std::memory_order_seq_cst);
        return exp;
    };
    switch (width) {
        case 1: return cas(ptr);
        case 2: if (isAligned<uint16_t>(ptr)) return cas(reinterpret_cast<uint16_t*>(ptr)); break;
        case 4: if (isAligned<uint32_t>(ptr)) return cas(reinterpret_cast<uint32_t*>(ptr)); break;
        case 8: if (isAligned<uint64_t>(ptr)) return cas(reinterpret_cast<uint64_t*>(ptr)); break;
        default: break;
    }
    std::lock_guard<std::mutex> lock(fallbackAtomicMutex());
    const uint64_t mask = maskWidth(width);
    uint64_t oldBits = 0;
    std::memcpy(&oldBits, ptr, width);
    if (oldBits == (expected & mask)) {
        const uint64_t next = replacement & mask;
        std::memcpy(ptr, &next, width);
    }
    return oldBits;
}

Value rtAtomicsWait(Value viewVal, Value indexVal, Value expectedVal, Value timeoutVal) {
    Rooted<Value> view{viewVal};
    WaitTarget target;
    if (!validateWaitable("wait", view, indexVal, expectedVal, timeoutVal, /*requireShared=*/true,
                          /*withValueAndTimeout=*/true, target)) {
        return Value::fromUndefined();
    }
    auto* ta = view.get().asObject<TypedArrayHeader>();
    if (target.index >= ta->length) return rtThrowRangeError("Invalid atomic access index");
    auto* buf = ta->buffer.asObject<ArrayBufferHeader>();
    const uint32_t width = target.isBigInt ? 8u : 4u;
    const void* addr = buf->data() + ta->byteOffset + static_cast<size_t>(target.index) * width;
    SharedBlockRetainer retain{rtFindSharedStore(buf->externalPtrBits)};
    // parseTimeout has no deadline past 1e12 ms, so the product fits.
    const int64_t timeoutNs = target.hasDeadline ? static_cast<int64_t>(target.timeoutMs * 1e6) : -1;
    switch (rtAtomicsWaitAddress(addr, width, target.expected, timeoutNs)) {
        case 0: return rtMakeString("ok");
        case 1: return rtMakeString("not-equal");
        default: return rtMakeString("timed-out");
    }
}

uint32_t rtAtomicsWaitAddress(const void* addr, uint32_t width, int64_t expected, int64_t timeoutNs) {
    // A deadline a century away is none, and could overflow the clock.
    constexpr int64_t kLongestNs = int64_t{4'000'000'000'000'000'000};
    const bool hasDeadline = timeoutNs >= 0 && timeoutNs < kLongestNs;
    const auto deadline =
        hasDeadline ? Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(timeoutNs))
                    : Clock::time_point::max();

    auto node = std::make_shared<WaiterNode>();
    node->kind = WaiterKind::Sync;
    node->addr = addr;

    WaitTable& wt = waitTable();
    std::unique_lock<std::mutex> lock(wt.mu);
    if (loadSigned(addr, width == 8) != expected) return 1;
    if (hasDeadline && timeoutNs == 0) return 2;

    wt.queues[addr].push_back(node);
    struct QueueGuard {
        WaitTable& wt;
        const std::shared_ptr<WaiterNode>& node;
        std::unique_lock<std::mutex>& lock;
        ~QueueGuard() {
            if (!lock.owns_lock()) lock.lock();
            removeWaiterLocked(wt, node);
        }
    } guard{wt, node, lock};

    bool terminated = false;
    while (!node->notified.load(std::memory_order_acquire)) {
        if (rtTerminationRequested()) {
            terminated = true;
            break;
        }
        const auto slice = Clock::now() + std::chrono::milliseconds(50);
        const auto wakeAt = hasDeadline && deadline < slice ? deadline : slice;
        node->cv.wait_until(lock, wakeAt);
        if (node->notified.load(std::memory_order_acquire)) break;
        if (hasDeadline && Clock::now() >= deadline) break;
        lock.unlock();
        rtServiceHostInterrupt();
        lock.lock();
        if (node->notified.load(std::memory_order_acquire)) break;
    }
    const bool woke = node->notified.load(std::memory_order_acquire);
    removeWaiterLocked(wt, node);
    lock.unlock();

    if (terminated) rtServiceInterrupt();
    return woke ? 0 : 2;
}

Value rtAtomicsNotify(Value viewVal, Value indexVal, Value countVal) {
    Rooted<Value> view{viewVal};
    Rooted<Value> countRoot{countVal};
    WaitTarget target;
    if (!validateWaitable("notify", view, indexVal, Value::fromUndefined(), Value::fromUndefined(),
                          /*requireShared=*/false, /*withValueAndTimeout=*/false, target)) {
        return Value::fromUndefined();
    }
    uint32_t count = std::numeric_limits<uint32_t>::max();
    if (!countRoot.get().isUndefined()) {
        const double c = typed_array_internal::toInteger(rtToNumber(countRoot.get()));
        if (c <= 0.0) count = 0;
        else if (!std::isfinite(c) || c >= static_cast<double>(std::numeric_limits<uint32_t>::max())) {
            count = std::numeric_limits<uint32_t>::max();
        } else {
            count = static_cast<uint32_t>(c);
        }
    }
    auto* ta = view.get().asObject<TypedArrayHeader>();
    if (target.index >= ta->length) return Value::fromDouble(0.0);
    auto* buf = ta->buffer.asObject<ArrayBufferHeader>();
    if (!buf->isShared() || count == 0) return Value::fromDouble(0.0);

    const uint32_t width = target.isBigInt ? 8u : 4u;
    const void* addr = buf->data() + ta->byteOffset + static_cast<size_t>(target.index) * width;
    return Value::fromDouble(static_cast<double>(rtAtomicsNotifyAddress(addr, count)));
}

uint32_t rtAtomicsNotifyAddress(const void* addr, uint32_t count) {
    WaitTable& wt = waitTable();
    std::vector<std::shared_ptr<WaiterNode>> toNotify;
    {
        std::lock_guard<std::mutex> lock(wt.mu);
        auto it = wt.queues.find(addr);
        if (it == wt.queues.end()) return 0;
        auto& q = it->second;
        while (!q.empty() && toNotify.size() < count) {
            std::shared_ptr<WaiterNode> node = q.front();
            q.pop_front();
            node->removed = true;
            node->notified.store(true, std::memory_order_release);
            toNotify.push_back(std::move(node));
        }
        if (q.empty()) wt.queues.erase(it);
    }
    for (const auto& node : toNotify) {
        if (node->kind == WaiterKind::Sync) {
            node->cv.notify_one();
        } else if (node->wake) {
            std::lock_guard<std::mutex> wakeLock(node->wake->mu);
            if (node->wake->active && node->wake->fn) node->wake->fn(node->wake->arg);
        }
    }
    return static_cast<uint32_t>(toNotify.size());
}

Value rtAtomicsWaitAsync(Value viewVal, Value indexVal, Value expectedVal, Value timeoutVal) {
    Rooted<Value> view{viewVal};
    WaitTarget target;
    if (!validateWaitable("waitAsync", view, indexVal, expectedVal, timeoutVal, /*requireShared=*/true,
                          /*withValueAndTimeout=*/true, target)) {
        return Value::fromUndefined();
    }
    auto* ta = view.get().asObject<TypedArrayHeader>();
    if (target.index >= ta->length) return rtThrowRangeError("Invalid atomic access index");
    auto* buf = ta->buffer.asObject<ArrayBufferHeader>();
    const uint64_t extBits = buf->externalPtrBits;
    const uint32_t width = target.isBigInt ? 8u : 4u;
    const void* addr = buf->data() + ta->byteOffset + static_cast<size_t>(target.index) * width;

    ensureAsyncWaiterRoots();
    Rooted<Value> promise{rtNewPromise()};
    auto node = std::make_shared<WaiterNode>();
    node->kind = WaiterKind::Async;
    node->addr = addr;
    node->block = rtFindSharedStore(extBits);
    node->wake = t_asyncWake;
    node->hasDeadline = target.hasDeadline;
    node->deadline =
        target.hasDeadline ? Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                                std::chrono::duration<double, std::milli>(target.timeoutMs))
                           : Clock::time_point::max();

    bool notEqual = false;
    bool zeroTimeout = false;
    {
        WaitTable& wt = waitTable();
        std::lock_guard<std::mutex> lock(wt.mu);
        if (loadSigned(addr, target.isBigInt) != target.expected) {
            notEqual = true;
        } else if (target.hasDeadline && target.timeoutMs <= 0.0) {
            zeroTimeout = true;
        } else {
            wt.queues[addr].push_back(node);
        }
    }
    if (notEqual) return makeWaitAsyncResult(false, rtMakeString("not-equal"));
    if (zeroTimeout) return makeWaitAsyncResult(false, rtMakeString("timed-out"));

    t_asyncWaiters.push_back(AsyncEntry{promise.get(), std::move(node)});
    return makeWaitAsyncResult(true, promise.get());
}

bool rtHasReadyAsyncAtomicsWaiters() noexcept {
    if (!t_settlingWaiters.empty()) return true;
    if (t_asyncWaiters.empty()) return false;
    const Clock::time_point now = Clock::now();
    for (const AsyncEntry& entry : t_asyncWaiters) {
        if (entry.node->notified.load(std::memory_order_acquire)) return true;
        if (entry.node->hasDeadline && now >= entry.node->deadline) return true;
    }
    return false;
}

void rtDrainAsyncAtomicsWaiters() {
    if (t_asyncWaiters.empty() && t_settlingWaiters.empty()) return;
    const Clock::time_point now = Clock::now();
    WaitTable& wt = waitTable();

    std::vector<AsyncEntry> kept;
    kept.reserve(t_asyncWaiters.size());

    {
        std::lock_guard<std::mutex> lock(wt.mu);
        for (AsyncEntry& entry : t_asyncWaiters) {
            const auto& node = entry.node;
            if (node->notified.load(std::memory_order_acquire)) {
                t_settlingWaiters.emplace_back(entry.promise, true);
            } else if (node->hasDeadline && now >= node->deadline) {
                removeWaiterLocked(wt, node);
                t_settlingWaiters.emplace_back(entry.promise, false);
            } else {
                kept.push_back(std::move(entry));
            }
        }
    }
    t_asyncWaiters = std::move(kept);

    std::reverse(t_settlingWaiters.begin(), t_settlingWaiters.end());
    while (!t_settlingWaiters.empty()) {
        const auto [pVal, ok] = t_settlingWaiters.back();
        t_settlingWaiters.pop_back();
        Rooted<Value> p{pVal};
        Rooted<Value> res{rtMakeString(ok ? "ok" : "timed-out")};
        rtResolvePromise(p, res);
    }
}

void rtClearThreadAsyncAtomicsWaiters() noexcept {
    t_asyncTls.clear();
}

void rtWakeAllSyncAtomicsWaiters() noexcept {
    std::vector<std::shared_ptr<WaiterNode>> syncNodes;
    {
        WaitTable& wt = waitTable();
        std::lock_guard<std::mutex> lock(wt.mu);
        for (const auto& [addr, q] : wt.queues) {
            for (const auto& node : q) {
                if (node->kind == WaiterKind::Sync) syncNodes.push_back(node);
            }
        }
    }
    for (const auto& node : syncNodes) {
        node->cv.notify_all();
    }
}

void rtSetAtomicsWaitWakeCallback(AtomicsWaitWakeFn fn, void* arg) noexcept {
    if (t_asyncWake) {
        std::lock_guard<std::mutex> lock(t_asyncWake->mu);
        t_asyncWake->active = false;
        t_asyncWake->fn = nullptr;
        t_asyncWake->arg = nullptr;
    }
    t_asyncWake.reset();
    if (fn) {
        auto h = std::make_shared<AsyncWakeHandle>();
        h->fn = fn;
        h->arg = arg;
        h->active = true;
        t_asyncWake = std::move(h);
    }
}

std::function<void()> rtAsyncWaker() {
    if (!t_asyncWake) return {};
    return [handle = t_asyncWake] {
        std::lock_guard<std::mutex> lock(handle->mu);
        if (handle->active && handle->fn) handle->fn(handle->arg);
    };
}

double rtNextAsyncAtomicsTimeoutMs() noexcept {
    if (!t_settlingWaiters.empty()) return 0.0;
    if (t_asyncWaiters.empty()) return std::numeric_limits<double>::infinity();
    const Clock::time_point now = Clock::now();
    double soonest = std::numeric_limits<double>::infinity();
    for (const AsyncEntry& entry : t_asyncWaiters) {
        if (entry.node->notified.load(std::memory_order_acquire)) return 0.0;
        if (!entry.node->hasDeadline) continue;
        if (now >= entry.node->deadline) return 0.0;
        const double remMs = std::chrono::duration<double, std::milli>(entry.node->deadline - now).count();
        soonest = std::min(soonest, std::max(0.0, remMs));
    }
    return soonest;
}

}  // namespace bronze::runtime
