#pragma once

#include <string>

#include "il/il.h"

namespace bronze::check {

// Reconstructs structured, executable JavaScript source for a single high-level
// (pre-repr, non-speculated) Bronze IL function. Fails closed (returns false)
// when the function contains unmodeled dynamic/closure/exception/coroutine ops.
bool decompileIlFunctionToJs(const il::Module& mod,
                             const il::Function& fn,
                             std::string& outJs,
                             std::string* errOut = nullptr);

}  // namespace bronze::check
