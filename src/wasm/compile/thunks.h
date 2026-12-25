#pragma once

#include "wasm/rt/signature.h"

#include <span>

namespace bronze::wasm {

// Fills in the code of each signature that has none.
// The code lives as long as the process. Any thread; compileModule does it for
// every signature the module names.
void compileSignatureThunks(std::span<const Signature* const> signatures);

}  // namespace bronze::wasm
