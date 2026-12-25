#include "wasm/rt/helpers.h"

#include "abi/bronze_abi.h"
#include "runtime/atomics_wait.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/rt_roots.h"
#include "wasm/rt/cells.h"
#include "wasm/rt/runtime.h"
#include "wasm/rt/store.h"

#include <algorithm>
#include <cstring>

namespace bronze::wasm {

namespace {

bool fits(uint64_t at, uint64_t count, uint64_t size) { return at <= size && count <= size - at; }

template <typename Fn>
void* address(Fn* function) {
    return reinterpret_cast<void*>(function);
}

}  // namespace

void trapHelper(uint32_t trap) { raiseTrap(static_cast<Trap>(trap)); }

void stackCheck() {
    uint64_t error = 0;
    try {
        bronze_stack_overflow();
        return;
    } catch (const brass::runtime::BrassException& e) {
        error = e.value().raw();
    }
    Store::current().noteTrap(Value(error));
    throw brass::runtime::BrassException(brass::HostValue::from_raw(error));
}

// ---------------------------------------------------------------- Memory

int64_t memoryGrow(InstanceData* instance, uint32_t memory, uint64_t delta) {
    return instance->self->memory(memory)->grow(delta);
}

void memoryCopy(InstanceData* instance, uint32_t toMemory, uint32_t fromMemory, uint64_t to, uint64_t from,
                uint64_t count) {
    const MemoryObject& target = *instance->self->memory(toMemory);
    const MemoryObject& source = *instance->self->memory(fromMemory);
    if (!fits(to, count, target.byteLength()) || !fits(from, count, source.byteLength())) {
        raiseTrap(Trap::MemoryOutOfBounds);
    }
    std::memmove(target.base() + to, source.base() + from, static_cast<size_t>(count));
}

void memoryFill(InstanceData* instance, uint32_t memory, uint64_t to, uint32_t value, uint64_t count) {
    const MemoryObject& target = *instance->self->memory(memory);
    if (!fits(to, count, target.byteLength())) raiseTrap(Trap::MemoryOutOfBounds);
    std::memset(target.base() + to, static_cast<int>(value & 0xFF), static_cast<size_t>(count));
}

void memoryInit(InstanceData* instance, uint32_t memory, uint32_t segment, uint64_t to, uint64_t from,
                uint64_t count) {
    const MemoryObject& target = *instance->self->memory(memory);
    const std::span<const uint8_t> bytes = instance->self->dataSegment(segment);
    if (!fits(to, count, target.byteLength()) || !fits(from, count, bytes.size())) {
        raiseTrap(Trap::MemoryOutOfBounds);
    }
    if (count != 0) std::memcpy(target.base() + to, bytes.data() + from, static_cast<size_t>(count));
}

void dataDrop(InstanceData* instance, uint32_t segment) { instance->self->dropData(segment); }

// ---------------------------------------------------------------- Tables

int64_t tableGrow(InstanceData* instance, uint32_t table, uint64_t delta, uint64_t bits) {
    return instance->self->table(table)->grow(delta, bits);
}

void tableFill(InstanceData* instance, uint32_t table, uint64_t at, uint64_t bits, uint64_t count) {
    const TableData& data = *instance->self->table(table)->data();
    if (!fits(at, count, data.size)) raiseTrap(Trap::TableOutOfBounds);
    std::fill_n(data.elements + at, static_cast<size_t>(count), bits);
}

void tableCopy(InstanceData* instance, uint32_t toTable, uint32_t fromTable, uint64_t to, uint64_t from,
               uint64_t count) {
    const TableData& target = *instance->self->table(toTable)->data();
    const TableData& source = *instance->self->table(fromTable)->data();
    if (!fits(to, count, target.size) || !fits(from, count, source.size)) raiseTrap(Trap::TableOutOfBounds);
    if (count != 0) {
        std::memmove(target.elements + to, source.elements + from, static_cast<size_t>(count) * sizeof(uint64_t));
    }
}

void tableInit(InstanceData* instance, uint32_t table, uint32_t segment, uint64_t to, uint64_t from,
               uint64_t count) {
    const TableData& data = *instance->self->table(table)->data();
    const std::span<const uint64_t> elements = instance->self->elementSegment(segment);
    if (!fits(to, count, data.size)) raiseTrap(Trap::TableOutOfBounds);
    if (!fits(from, count, elements.size())) raiseTrap(Trap::ElementSegmentOutOfBounds);
    std::copy_n(elements.data() + from, static_cast<size_t>(count), data.elements + to);
}

void elemDrop(InstanceData* instance, uint32_t segment) { instance->self->dropElements(segment); }

// ---------------------------------------------------------------- Atomics

namespace {

bool isShared(const InstanceData* instance, uint32_t memory) {
    return instance->self->memory(memory)->data()->sharedBytes != nullptr;
}

uint32_t atomicWait(const void* at, uint32_t width, int64_t expected, int64_t timeoutNs) {
    return static_cast<uint32_t>(runtime::rtAtomicsWaitAddress(at, width, expected, timeoutNs));
}

}  // namespace

uint32_t atomicWait32(InstanceData* instance, uint32_t memory, const void* at, uint32_t expected,
                      int64_t timeoutNs) {
    if (!isShared(instance, memory)) raiseTrap(Trap::WaitNotAllowed);
    return atomicWait(at, 4, static_cast<int32_t>(expected), timeoutNs);
}

uint32_t atomicWait64(InstanceData* instance, uint32_t memory, const void* at, uint64_t expected,
                      int64_t timeoutNs) {
    if (!isShared(instance, memory)) raiseTrap(Trap::WaitNotAllowed);
    return atomicWait(at, 8, static_cast<int64_t>(expected), timeoutNs);
}

uint32_t atomicNotify(InstanceData* instance, uint32_t memory, const void* at, uint32_t count) {
    // No other thread can wait on a memory no other thread has.
    return isShared(instance, memory) ? runtime::rtAtomicsNotifyAddress(at, count) : 0;
}

uint64_t atomicLoad(const uint8_t* at, uint32_t width) { return runtime::rtAtomicLoadBytes(at, width); }

void atomicStore(uint8_t* at, uint32_t width, uint64_t value) { runtime::rtAtomicStoreBytes(at, width, value); }

uint64_t atomicRmw(uint8_t* at, uint32_t width, uint32_t op, uint64_t operand) {
    return runtime::rtAtomicRmwBytes(at, width, static_cast<int>(op), operand);
}

uint64_t atomicCmpxchg(uint8_t* at, uint32_t width, uint64_t expected, uint64_t replacement) {
    // A comparison value wider than the access never matches.
    if (expected >> (width * 8) != 0) return runtime::rtAtomicLoadBytes(at, width);
    return runtime::rtAtomicCompareExchangeBytes(at, width, expected, replacement);
}

// ---------------------------------------------------------------- Exceptions

void throwTag(ThreadContext* ctx, TagObject* tag) {
    ShadowStackFrame frame;
    const Value exception = makeException(tag, {ctx->results, tag->signature().params.size()});
    runtime::rtThrow(exception);
}

void throwRef(uint64_t exception) {
    if (exception == kNullExnBits) raiseTrap(Trap::RethrowNull);
    runtime::rtThrow(Value(exception));
}

uint32_t exceptionMatches(ThreadContext* ctx, uint64_t exception, const TagObject* tag) {
    const ExceptionData* data = exceptionOf(Value(exception));
    if (!data || data->tag != tag) return 0;
    std::copy(data->payload.begin(), data->payload.end(), ctx->results);
    return 1;
}

uint32_t exceptionCatchable(uint64_t exception) { return Store::current().isTrap(exception) ? 0 : 1; }

// ---------------------------------------------------------------- Vectors

void vectorShuffle(uint8_t* io, uint64_t lanesLow, uint64_t lanesHigh) {
    uint8_t lanes[16];
    std::memcpy(lanes, &lanesLow, 8);
    std::memcpy(lanes + 8, &lanesHigh, 8);
    uint8_t out[16];
    for (int i = 0; i < 16; ++i) out[i] = io[lanes[i] & 31];
    std::memcpy(io, out, 16);
}

void vectorSwizzle(uint8_t* io) {
    uint8_t out[16];
    for (int i = 0; i < 16; ++i) out[i] = io[16 + i] < 16 ? io[io[16 + i]] : uint8_t{0};
    std::memcpy(io, out, 16);
}

std::span<const Helper> runtimeHelpers() {
    static const Helper helpers[] = {
        {"hostCall", address(&hostCall), HelperKind::Collects},
        {"trap", address(&trapHelper), HelperKind::Collects},
        {"stackCheck", address(&stackCheck), HelperKind::Collects},
        {"memoryGrow", address(&memoryGrow), HelperKind::Collects},
        {"memoryCopy", address(&memoryCopy), HelperKind::Collects},
        {"memoryFill", address(&memoryFill), HelperKind::Collects},
        {"memoryInit", address(&memoryInit), HelperKind::Collects},
        {"dataDrop", address(&dataDrop), HelperKind::NoCollect},
        {"tableGrow", address(&tableGrow), HelperKind::NoCollect},
        {"tableFill", address(&tableFill), HelperKind::Collects},
        {"tableCopy", address(&tableCopy), HelperKind::Collects},
        {"tableInit", address(&tableInit), HelperKind::Collects},
        {"elemDrop", address(&elemDrop), HelperKind::NoCollect},
        {"atomicWait32", address(&atomicWait32), HelperKind::Collects},
        {"atomicWait64", address(&atomicWait64), HelperKind::Collects},
        {"atomicNotify", address(&atomicNotify), HelperKind::NoCollect},
        {"atomicLoad", address(&atomicLoad), HelperKind::NoCollect},
        {"atomicStore", address(&atomicStore), HelperKind::NoCollect},
        {"atomicRmw", address(&atomicRmw), HelperKind::NoCollect},
        {"atomicCmpxchg", address(&atomicCmpxchg), HelperKind::NoCollect},
        {"throwTag", address(&throwTag), HelperKind::Collects},
        {"throwRef", address(&throwRef), HelperKind::Collects},
        {"exceptionMatches", address(&exceptionMatches), HelperKind::NoCollect},
        {"exceptionCatchable", address(&exceptionCatchable), HelperKind::NoCollect},
        {"vectorShuffle", address(&vectorShuffle), HelperKind::NoCollect},
        {"vectorSwizzle", address(&vectorSwizzle), HelperKind::NoCollect},
        {"interruptPoll", address(&bronze_interrupt_poll), HelperKind::Collects},
        {"newStruct", address(&newStruct), HelperKind::Collects},
        {"newArray", address(&newArray), HelperKind::Collects},
        {"newArrayData", address(&newArrayData), HelperKind::Collects},
        {"newArrayElem", address(&newArrayElem), HelperKind::Collects},
        {"storeRef", address(&storeRef), HelperKind::NoCollect},
        {"storeFunc", address(&storeFunc), HelperKind::NoCollect},
        {"arrayFill", address(&arrayFill), HelperKind::Collects},
        {"arrayCopy", address(&arrayCopy), HelperKind::Collects},
        {"arrayInitData", address(&arrayInitData), HelperKind::Collects},
        {"arrayInitElem", address(&arrayInitElem), HelperKind::Collects},
        {"refTest", address(&refTest), HelperKind::NoCollect},
        {"funcTest", address(&funcTest), HelperKind::NoCollect},
        {"typeTest", address(&typeTest), HelperKind::NoCollect},
        {"externalize", address(&externalize), HelperKind::Collects},
        {"internalize", address(&internalize), HelperKind::NoCollect},
    };
    return helpers;
}

}  // namespace bronze::wasm
