#pragma once

#include <cstdint>

#include "runtime/gc.h"
#include "runtime/value.h"

// What the runtime asks of the WebAssembly API (src/wasm/api), which links
// against the runtime and not the other way round. The API registers itself
// once for the process; an image without it has no `WebAssembly` global and no
// buffer belongs to a memory.

namespace bronze::runtime {

struct WasmHooks {
    // The current realm's `WebAssembly`, made on the first call.
    Value (*namespaceObject)() = nullptr;
    // Whether `buffer` is a WebAssembly.Memory's ArrayBuffer, which only the
    // memory may detach.
    bool (*isMemoryBuffer)(Value buffer) = nullptr;
    // ArrayBuffer.prototype.resize and SharedArrayBuffer.prototype.grow of a
    // memory's resizable buffer: false for any other buffer, RangeError when
    // the memory cannot have the length.
    bool (*resizeBuffer)(Rooted<Value>& buffer, uint32_t newByteLength) = nullptr;
    // Structured clone within the thread of a WebAssembly.Module or a shared
    // WebAssembly.Memory; false for anything else.
    bool (*clone)(Rooted<Value>& in, Rooted<Value>& out) = nullptr;
};

void rtSetWasmHooks(const WasmHooks* hooks) noexcept;
// Null in an image without the API.
const WasmHooks* rtWasmHooks() noexcept;

bool rtIsWasmMemoryBuffer(Value buffer);

}  // namespace bronze::runtime
