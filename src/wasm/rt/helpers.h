#pragma once

#include "wasm/rt/abi.h"

#include <cstdint>
#include <span>

// The functions compiled code calls. Each is known to it by the name in
// runtimeHelpers(), never by its C++ one.
//
// `Collects` functions may run a collection, throw or run JS; `NoCollect` ones
// do none of these.

namespace bronze::wasm {

class TagObject;

enum class HelperKind : uint8_t { Collects, NoCollect };

struct Helper {
    const char* name;
    void* address;
    HelperKind kind;
};
std::span<const Helper> runtimeHelpers();

// "hostCall": what a host function's code runs, once its arguments are in
// `slots`; the results follow them there.
void hostCall(HostInstance* instance, Slot* slots);

// "trap": Trap as its number. Does not return.
[[noreturn]] void trapHelper(uint32_t trap);
// "stackCheck": called when the stack pointer is below the thread's limit.
// Throws the stack overflow, which no catch clause sees, or services the
// interrupt that armed the limit and returns.
void stackCheck();

// "memoryGrow", "memoryCopy", "memoryFill", "memoryInit", "dataDrop". The copies
// trap on a range out of bounds before writing anything. Memories by index.
int64_t memoryGrow(InstanceData* instance, uint32_t memory, uint64_t delta);
void memoryCopy(InstanceData* instance, uint32_t toMemory, uint32_t fromMemory, uint64_t to, uint64_t from,
                uint64_t count);
void memoryFill(InstanceData* instance, uint32_t memory, uint64_t to, uint32_t value, uint64_t count);
void memoryInit(InstanceData* instance, uint32_t memory, uint32_t segment, uint64_t to, uint64_t from,
                uint64_t count);
void dataDrop(InstanceData* instance, uint32_t segment);

// "tableGrow", "tableFill", "tableCopy", "tableInit", "elemDrop"; tables by index.
int64_t tableGrow(InstanceData* instance, uint32_t table, uint64_t delta, uint64_t bits);
void tableFill(InstanceData* instance, uint32_t table, uint64_t at, uint64_t bits, uint64_t count);
void tableCopy(InstanceData* instance, uint32_t toTable, uint32_t fromTable, uint64_t to, uint64_t from,
               uint64_t count);
void tableInit(InstanceData* instance, uint32_t table, uint32_t segment, uint64_t to, uint64_t from,
               uint64_t count);
void elemDrop(InstanceData* instance, uint32_t segment);

// "atomicWait32", "atomicWait64", "atomicNotify", on a checked, aligned address.
uint32_t atomicWait32(InstanceData* instance, uint32_t memory, const void* address, uint32_t expected,
                      int64_t timeoutNs);
uint32_t atomicWait64(InstanceData* instance, uint32_t memory, const void* address, uint64_t expected,
                      int64_t timeoutNs);
uint32_t atomicNotify(InstanceData* instance, uint32_t memory, const void* address, uint32_t count);
// "atomicLoad", "atomicStore", "atomicRmw", "atomicCmpxchg": of 1 or 2 bytes,
// zero-extended. `op` is add, sub, and, or, xor, exchange from 0.
uint64_t atomicLoad(const uint8_t* address, uint32_t width);
void atomicStore(uint8_t* address, uint32_t width, uint64_t value);
uint64_t atomicRmw(uint8_t* address, uint32_t width, uint32_t op, uint64_t operand);
uint64_t atomicCmpxchg(uint8_t* address, uint32_t width, uint64_t expected, uint64_t replacement);

// "throwTag": the payload is in ThreadContext::results. "throwRef": an exnref.
[[noreturn]] void throwTag(ThreadContext* ctx, TagObject* tag);
[[noreturn]] void throwRef(uint64_t exception);
// "exceptionMatches": whether a caught value is a WebAssembly exception of
// `tag`, with its payload in ThreadContext::results if so. "exceptionCatchable":
// whether `catch_all` takes it: everything but a trap.
uint32_t exceptionMatches(ThreadContext* ctx, uint64_t exception, const TagObject* tag);
uint32_t exceptionCatchable(uint64_t exception);

// "vectorShuffle", "vectorSwizzle": of the two 16-byte vectors at `io`, into the
// first.
void vectorShuffle(uint8_t* io, uint64_t lanesLow, uint64_t lanesHigh);
void vectorSwizzle(uint8_t* io);

}  // namespace bronze::wasm
