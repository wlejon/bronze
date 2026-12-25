#pragma once

// WebAssembly objects in a host's messages between threads: what of a
// WebAssembly.Module or a shared WebAssembly.Memory crosses, apart from any
// JS heap. A companion of embed_clone.h, with its moving-heap contract.

#include <memory>

#include "embed/embed.h"

namespace bronze::embed {

// A compiled module, or a reference to a shared memory's bytes. Immutable; any
// thread may hold, adopt and drop one.
struct SharedWasm;

// Whether `v` is a WebAssembly object of any class, an exported function
// aside. Allocates nothing.
BRONZE_EMBED_API bool isWasmObject(Value v) noexcept;

// What a message carries for `v`: null when it is neither a Module nor a
// shared Memory, which for a WebAssembly object is a DataCloneError.
// Allocates nothing on the JS heap.
BRONZE_EMBED_API std::shared_ptr<const SharedWasm> shareWasm(Value v);

// The object in the calling thread's current realm: a Module over the same
// compiled code, a Memory over the same bytes. ALLOCATES.
BRONZE_EMBED_API Value adoptWasm(const SharedWasm& shared);

// Whether `v` is the unshared ArrayBuffer of a WebAssembly.Memory, which no
// transfer list may detach. Allocates nothing.
BRONZE_EMBED_API bool isWasmMemoryBuffer(Value v) noexcept;

}  // namespace bronze::embed
