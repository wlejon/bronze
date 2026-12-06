#pragma once

// Process-wide registry of C++ host fast-call callees and HostClass brand
// pointers (populated automatically by embed_bind.h and HostClass::install).

#include <cstdint>
#include <string_view>

#include "abi/bronze_host_fast.h"

namespace bronze::runtime {

// Register a HostClass brand pointer under its JS class name (process-lifetime).
void rtRegisterHostBrand(std::string_view className, const void* hostClassPtr);
// Record inheritance edge `derived -> base` for slow-path unwrap lineage checks.
void rtRegisterHostBrandParent(const void* derivedBrand, const void* baseBrand);
// Lookup tagged brand word `uintptr_t(hostClassPtr) | BRONZE_ABI_HOST_BRAND_BIT`, or 0.
uint64_t rtLookupHostBrandByName(std::string_view className);

// Register a host fast-call callee (keyed by both `genericCodePtr` and `desc.key`).
void rtRegisterHostFastCallee(const abi::HostFastDesc& desc);
// Lookup stable harvest key (`"host:..."`) for a FunctionHeader::code pointer, or nullptr.
const char* rtLookupHostFastKey(const void* genericCodePtr);
// Lookup full descriptor by `"host:..."` key.
bool rtLookupHostFastDesc(std::string_view key, abi::HostFastDesc& out);

}  // namespace bronze::runtime
