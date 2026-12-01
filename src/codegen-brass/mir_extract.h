#pragma once

#include <brass/mir/module.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace bronze::codegen {

// Extracts functions from `mod` whose names contain `fnPattern` into a
// standalone, brass-opt-parseable MIR text string (`outMir`). Preserves module
// attributes (pinned_tls_register, pinned_constants, young_range,
// tagged_allocator, interrupt_poll), referenced string globals and externs,
// and turns internal callees outside the matched set into `extern` symbols.
bool extractMirFunctions(const brass::Module& mod, std::string_view fnPattern, std::string& outMir,
                         std::vector<std::string>& matchedNames, std::string* errOut = nullptr);

}  // namespace bronze::codegen
