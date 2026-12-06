#pragma once

// Speculator helpers for compiler-aware JS <-> C++ host fast calls
// (`MemberMethod`, `MemberGet`, `MemberSet`, `MethodSlot`).

#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_host_fast.h"
#include "il/il.h"
#include "opt/speculate/guard_builder.h"

namespace bronze::opt::speculate {

// Returns (or creates) the external IL function index for `"hostgeneric <key>"`
// used by `MemberCell` / `MemberPublish` / `FnCodeIs` to verify `fn->code`.
uint32_t internHostGenericImport(il::Module& module, const abi::HostFastDesc& desc);

// Emits guarded scalar arg coercions, inline HostClass brand unwrap, direct
// typed C-ABI fast call, mandatory `KeepAlive`, and return value boxing.
// Guard failures jump to `fallbackBlock` (cold generic arm / exitBefore).
ValueId emitHostFastCallValue(GuardBuilder& b, const abi::HostFastDesc& desc, ValueId receiver,
                              const std::vector<ValueId>& args, BlockId fallbackBlock);

}  // namespace bronze::opt::speculate
