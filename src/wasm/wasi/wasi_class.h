#pragma once

#include "runtime/value.h"

// The `WASI` class of Node's node:wasi, over a wasi::Process:
//
//   const wasi = new WASI({ version: 'preview1', args, env, preopens });
//   const instance = await WebAssembly.instantiate(module, wasi.getImportObject());
//   const exitCode = wasi.start(instance);
//
// A program reaches the folders in `preopens` and no others. Whoever can
// construct the class chooses those folders, so it is for a host to hand to code
// it trusts with files: no realm has it otherwise.

namespace bronze::wasm::wasi {

// The current realm's constructor, made on first use. It is not a global.
Value wasiClass();

}  // namespace bronze::wasm::wasi
