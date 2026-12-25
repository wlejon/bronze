#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Runs the scripts of the specification's test suite: modules, calls and what
// is expected of them, over rt/runtime.h.

namespace bronze::wasm::wat {

struct WastResult {
    uint32_t passed = 0;
    uint32_t failed = 0;
    // Commands on a module that itself failed, whose failure is counted.
    uint32_t skipped = 0;
    std::vector<std::string> failures;  // "line: what", one per failure
};

// Needs the thread's runtime, as anything that runs WebAssembly does.
WastResult runWast(std::string_view source);

// Runs each file, and each .wast below each folder, in order of path. Prints
// what failed and the counts; the exit code is 1 if anything did.
int runWastPaths(const std::vector<std::string>& paths);

}  // namespace bronze::wasm::wat
