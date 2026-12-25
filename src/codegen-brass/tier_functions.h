#pragma once

#include <cstdint>
#include <functional>

#include "il/il.h"

namespace bronze::codegen {

// What support::tierPolicy() says of the functions of `module`, as lowered:
// an answer for opt::speculate::SpeculateOptions::mayOptimize, empty when every
// one may be optimized. Lists the module's functions first where the policy
// asks for that, a line each: the name compiled under, the source's name and
// file:line, tab-separated.
std::function<bool(uint32_t)> tierFilter(const il::Module& module);

}  // namespace bronze::codegen
