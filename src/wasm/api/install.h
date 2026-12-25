#pragma once

namespace bronze::wasm {

// Gives every realm of the process a `WebAssembly` global, made when a program
// first reads it (runtime/wasm_hooks.h). Call it before the first realm; once
// is enough, and more do nothing. The shared runtime installs itself.
void installWebAssembly();

}  // namespace bronze::wasm
