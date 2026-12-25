#include "wasm/api/internal.h"

// WebAssembly.Memory.

namespace bronze::wasm::api {

using runtime::rtThrowRangeError;
using runtime::rtThrowTypeError;

namespace {

constexpr uint64_t kPageBytes = 65536;

uint64_t construct(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Memory")};
    RootedArgs args{argc, argv};
    if (!args[0].isObject()) rtThrowTypeError("WebAssembly.Memory(): Argument 0 must be a memory descriptor");
    Rooted<Value> descriptor{args[0]};
    Limits limits = readLimits(descriptor, "WebAssembly.Memory()");
    const Value shared = get(descriptor, "shared");
    limits.shared = bronze_truthy(shared.rawBits());
    if (limits.shared && !limits.hasMax) {
        rtThrowTypeError("WebAssembly.Memory(): If shared is true, maximum property should be specified.");
    }
    const uint64_t most = limits.is64 ? kMaxMemory64Pages : kMaxMemory32Pages;
    if (limits.min > most) rtThrowRangeError("WebAssembly.Memory(): Property 'initial': value is above the upper bound");
    if (limits.hasMax && limits.max > most) {
        rtThrowRangeError("WebAssembly.Memory(): Property 'maximum': value is above the upper bound");
    }
    const Pinned<MemoryObject> memory = MemoryObject::create(limits);
    if (!memory) rtThrowRangeError("WebAssembly.Memory(): could not allocate memory");
    return wrapNew(memory.get(), ClassId::Memory, prototype).rawBits();
}

uint64_t grow(uint64_t, uint64_t self, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> object{Value(self)};
    RootedArgs args{argc, argv};
    auto* memory = receiver<MemoryObject>(self, ClassId::Memory, "Memory.grow()");
    const bool is64 = memory->limits().is64;
    const uint64_t delta = toAddress(args[0], is64, "WebAssembly.Memory.grow(): Argument 0");
    const int64_t before = memory->grow(delta);
    if (before < 0) rtThrowRangeError("WebAssembly.Memory.grow(): Maximum memory size exceeded");
    return fromAddress(static_cast<uint64_t>(before), is64).rawBits();
}

uint64_t bufferGet(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    Rooted<Value> object{Value(self)};
    return receiver<MemoryObject>(self, ClassId::Memory, "Memory.buffer")->buffer().rawBits();
}

uint64_t toResizableBuffer(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    Rooted<Value> object{Value(self)};
    auto* memory = receiver<MemoryObject>(self, ClassId::Memory, "Memory.toResizableBuffer()");
    if (!memory->limits().hasMax) {
        rtThrowTypeError("WebAssembly.Memory.toResizableBuffer(): Memory must have a maximum");
    }
    memory->setResizable(true);
    return memory->buffer().rawBits();
}

uint64_t toFixedLengthBuffer(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    Rooted<Value> object{Value(self)};
    auto* memory = receiver<MemoryObject>(self, ClassId::Memory, "Memory.toFixedLengthBuffer()");
    memory->setResizable(false);
    return memory->buffer().rawBits();
}

uint64_t typeOfMemory(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    const auto* memory = receiver<MemoryObject>(self, ClassId::Memory, "Memory.type()");
    Limits limits = memory->limits();
    limits.min = memory->pages();
    return memoryType(limits).rawBits();
}

constexpr Method kMethods[] = {
    {"grow", &grow, 1},
    {"type", &typeOfMemory, 0},
    {"toFixedLengthBuffer", &toFixedLengthBuffer, 0},
    {"toResizableBuffer", &toResizableBuffer, 0},
};
constexpr Attribute kAttributes[] = {{"buffer", &bufferGet, nullptr}};

}  // namespace

const ClassSpec& memoryClass() {
    static constexpr ClassSpec kSpec{"Memory", &construct, 1, kMethods, kAttributes, {}};
    return kSpec;
}

bool resizeMemoryBuffer(Rooted<Value>& buffer, uint32_t newByteLength) {
    MemoryObject* memory = memoryOfBuffer(buffer.get());
    if (!memory || !memory->isResizable()) return false;
    const uint64_t length = memory->byteLength();
    if (newByteLength < length || newByteLength % kPageBytes != 0) {
        rtThrowRangeError("WebAssembly.Memory: a buffer's new length must be a multiple of the page size no "
                          "less than the old length");
    }
    if (memory->grow((newByteLength - length) / kPageBytes) < 0) {
        rtThrowRangeError("WebAssembly.Memory: Maximum memory size exceeded");
    }
    return true;
}

}  // namespace bronze::wasm::api
