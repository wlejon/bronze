#include "runtime/exception.h"
#include "runtime/external_store.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/rt_state.h"
#include "runtime/shared_store.h"
#include "runtime/typed_array.h"
#include "wasm/rt/runtime.h"
#include "wasm/rt/store.h"

#include <algorithm>
#include <atomic>
#include <exception>

namespace bronze::wasm {

namespace {

constexpr uint64_t kPageBytes = 65536;
// The address space a memory64 whose maximum allows more asks for. Growth past
// what was reserved fails, as the specification lets it.
constexpr uint64_t kReserve64Pages = uint64_t{16} << 14;  // 16 GiB
// A JS buffer's length limit, in whole pages.
constexpr uint64_t kMaxSharedPages = kMaxByteLength / kPageBytes;

uint8_t* reserve(uint64_t bytes) {
    try {
        return static_cast<uint8_t*>(VirtualMemory::reserve(static_cast<size_t>(bytes)));
    } catch (const std::exception&) {
        return nullptr;
    }
}

}  // namespace

// The pages themselves, shared by the memory and the ArrayBuffers over them.
struct MemoryBlock {
    std::atomic<uint32_t> refs{1};
    uint8_t* base = nullptr;
    uint64_t reserved = 0;

    void drop() {
        if (refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        VirtualMemory::release(base, static_cast<size_t>(reserved));
        delete this;
    }
};

Pinned<MemoryObject> MemoryObject::create(const Limits& limits) {
    if (limits.shared) {
        const uint64_t maxPages = std::min(limits.hasMax ? limits.max : limits.min, kMaxSharedPages);
        if (limits.min > maxPages) return {};
        runtime::SharedBufferBlock* block =
            runtime::rtCreateSharedStore(static_cast<uint32_t>(limits.min * kPageBytes),
                                         static_cast<uint32_t>(maxPages * kPageBytes), /*growable=*/false);
        if (!block) return {};
        Pinned<MemoryObject> memory = createOverShared(block, limits);
        runtime::rtReleaseSharedStore(block);
        return memory;
    }

    const uint64_t typeMax = limits.is64 ? std::max(kReserve64Pages, limits.min) : kMaxMemory32Pages;
    uint64_t pages = limits.hasMax ? std::min(limits.max, typeMax) : typeMax;
    pages = std::max({pages, limits.min, uint64_t{1}});
    if (pages > SIZE_MAX / kPageBytes) return {};
    const uint64_t least = std::max(limits.min, uint64_t{1});
    uint8_t* base = reserve(pages * kPageBytes);
    while (!base && pages > least) {
        pages = std::max(pages / 2, least);
        base = reserve(pages * kPageBytes);
    }
    if (!base) return {};
    const uint64_t bytes = limits.min * kPageBytes;
    if (bytes != 0 && !VirtualMemory::commit(base, static_cast<size_t>(bytes))) {
        VirtualMemory::release(base, static_cast<size_t>(pages * kPageBytes));
        return {};
    }

    auto* memory = new MemoryObject(limits);
    memory->block_ = new MemoryBlock();
    memory->block_->base = base;
    memory->block_->reserved = pages * kPageBytes;
    memory->data_.base = base;
    memory->data_.bytes = bytes;
    Pinned<MemoryObject> pinned = Store::current().adopt(memory);
    runtime::rtAdjustExternalMemory(static_cast<int64_t>(bytes));
    return pinned;
}

Pinned<MemoryObject> MemoryObject::createOverShared(runtime::SharedBufferBlock* block, const Limits& limits) {
    auto* memory = new MemoryObject(limits);
    runtime::rtRetainSharedStore(block);
    memory->shared_ = block;
    memory->data_.base = block->bytes;
    memory->data_.sharedBytes = &block->byteLength;
    return Store::current().adopt(memory);
}

MemoryObject::~MemoryObject() {
    if (shared_) runtime::rtReleaseSharedStore(shared_);
    if (block_) {
        block_->drop();
        // At the thread's end the count it is taken from may be gone.
        if (Store::existing()) runtime::rtAdjustExternalMemory(-static_cast<int64_t>(data_.bytes));
    }
}

void MemoryObject::visitEdges(EdgeVisitor& visitor) { visitor.value(&buffer_); }

uint64_t MemoryObject::byteLength() const {
    return data_.sharedBytes ? data_.sharedBytes->load(std::memory_order_seq_cst) : data_.bytes;
}

void MemoryObject::dropBuffer() {
    if (buffer_ == kUndefinedBits) return;
    ShadowStackFrame frame;
    Rooted<Value> old{Value(buffer_)};
    buffer_ = kUndefinedBits;
    if (shared_) return;
    old.get().asObject<ArrayBufferHeader>()->setDetached();
    closeOrReopenViews(runtime::rtHeap(), old);
}

void MemoryObject::refreshBuffer() {
    if (buffer_ == kUndefinedBits) return;
    auto* header = Value(buffer_).asObject<ArrayBufferHeader>();
    // Past what an ArrayBuffer can be, the buffer stays at the most it can.
    const auto length = static_cast<uint32_t>(std::min<uint64_t>(byteLength(), header->maxByteLength));
    if (header->byteLength == length) return;
    header->byteLength = length;
    ShadowStackFrame frame;
    Rooted<Value> current{Value(buffer_)};
    closeOrReopenViews(runtime::rtHeap(), current);
}

void MemoryObject::setResizable(bool resizable) {
    if (resizable == resizable_) return;
    dropBuffer();
    resizable_ = resizable;
}

int64_t MemoryObject::grow(uint64_t deltaPages) {
    if (shared_) {
        uint32_t length = shared_->byteLength.load(std::memory_order_seq_cst);
        for (;;) {
            const uint64_t pages = length / kPageBytes;
            const uint64_t room = shared_->maxByteLength / kPageBytes - pages;
            if (deltaPages > room) return -1;
            const auto next = static_cast<uint32_t>((pages + deltaPages) * kPageBytes);
            if (shared_->byteLength.compare_exchange_weak(length, next, std::memory_order_seq_cst)) {
                if (resizable_) {
                    refreshBuffer();
                } else if (deltaPages != 0) {
                    dropBuffer();
                }
                return static_cast<int64_t>(pages);
            }
        }
    }

    const uint64_t pages = data_.bytes / kPageBytes;
    uint64_t most = block_->reserved / kPageBytes;
    if (limits_.hasMax) most = std::min(most, limits_.max);
    if (pages > most || deltaPages > most - pages) return -1;
    if (deltaPages != 0) {
        const uint64_t added = deltaPages * kPageBytes;
        if (!VirtualMemory::commit(data_.base + data_.bytes, static_cast<size_t>(added))) return -1;
        data_.bytes += added;
        runtime::rtAdjustExternalMemory(static_cast<int64_t>(added));
    }
    if (resizable_) {
        refreshBuffer();
    } else {
        dropBuffer();
    }
    return static_cast<int64_t>(pages);
}

Value MemoryObject::buffer() {
    if (buffer_ != kUndefinedBits) {
        if (resizable_) {
            refreshBuffer();
        } else if (shared_ && Value(buffer_).asObject<ArrayBufferHeader>()->byteLength != byteLength()) {
            dropBuffer();  // another thread grew the memory
        }
        if (buffer_ != kUndefinedBits) return Value(buffer_);
    }
    Value made;
    if (shared_) {
        // Unless resizable, its length is the memory's now, for good.
        made = runtime::rtAdoptSharedStore(shared_);
        auto* header = made.asObject<ArrayBufferHeader>();
        header->maxByteLength = resizable_ ? shared_->maxByteLength : header->byteLength;
    } else {
        if (data_.bytes > kMaxByteLength) {
            runtime::rtThrowRangeError("WebAssembly.Memory.buffer: the memory is longer than an ArrayBuffer can be");
        }
        block_->refs.fetch_add(1, std::memory_order_relaxed);
        made = runtime::rtCreateExternalArrayBuffer(
            data_.base, static_cast<uint32_t>(data_.bytes),
            [](void* block, uint8_t*) { static_cast<MemoryBlock*>(block)->drop(); }, block_);
        if (resizable_ && limits_.hasMax) {
            const uint64_t most = std::min(limits_.max, kMaxSharedPages) * kPageBytes;
            made.asObject<ArrayBufferHeader>()->maxByteLength =
                static_cast<uint32_t>(std::max(most, data_.bytes));
        }
    }
    if (resizable_) {
        auto* header = made.asObject<ArrayBufferHeader>();
        header->bufferFlags |= ArrayBufferHeader::kFlagResizable;
        trackBufferViews(runtime::rtHeap(), header);
    }
    buffer_ = made.rawBits();
    return made;
}

MemoryObject* memoryOfBuffer(Value buffer) {
    Store* store = Store::existing();
    if (!store || !buffer.isObject()) return nullptr;
    for (Entity* entity : store->entities()) {
        if (entity->kind() != Entity::Kind::Memory) continue;
        auto* memory = static_cast<MemoryObject*>(entity);
        if (memory->ownsBuffer(buffer)) return memory;
    }
    return nullptr;
}

bool isMemoryBuffer(Value buffer) {
    const MemoryObject* memory = memoryOfBuffer(buffer);
    return memory && !memory->sharedBlock();
}

}  // namespace bronze::wasm
