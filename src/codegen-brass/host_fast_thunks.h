#pragma once

// MIR thunk & inline HostClass brand-unwrap helper emission for compiler-aware
// JS <-> C++ host fast calls (`hostfast`, `hostgeneric`, `hostbrand` entries in
// il::Module::nativeImports). Extracted from brass_backend.cpp to keep every
// file well under 1,000 lines.

#include <string>
#include <utility>
#include <vector>

#include <brass/mir/module.hpp>

#include "il/il.h"

namespace bronze::codegen {

// Emits the inlineable `__bronze_unwrap_host_brand_fast(i64 objBits, i64 brandTag) -> i64`
// MIR helper whenever `mod` declares or calls it.
void ensureHostBrandUnwrapHelper(brass::Module& mod);

// Handles a `"hostgeneric ..."`, `"hostbrand ..."`, or `"hostfast ..."` entry
// in `emitNativeImportThunks`. Returns true if handled; false for legacy
// `registerNative` entries.
bool tryEmitHostFastImportThunk(brass::Module& mod, const il::Module::NativeImport& imp,
                                const il::Function& decl, brass::Function* thunk,
                                const std::vector<brass::Type>& paramTypes, brass::Type retType,
                                const std::string& entrySymbol, const std::string& importsSymbol,
                                int32_t slotOffset, bool perThread, bool inProcess, size_t importIndex,
                                std::vector<std::pair<std::string, void*>>* extraSymbols = nullptr);

}  // namespace bronze::codegen
