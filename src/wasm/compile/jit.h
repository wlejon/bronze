#pragma once

#include <brass/codegen/jit_exec.hpp>
#include <brass/mir/module.hpp>

#include <memory>

namespace bronze::wasm {

// Optimizes `ir`, which prepareIrModule (lower.h) made, and loads it with the
// runtime's helpers bound. `verify` checks it first. Throws std::runtime_error
// if brass refuses it. Any thread.
std::unique_ptr<brass::codegen::JitExecutionEngine> loadIr(brass::Module& ir, bool verify);

}  // namespace bronze::wasm
