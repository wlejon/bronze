#pragma once

#include "check/prove_operators.h"

#include <brass/mir/function.hpp>

#include <cstdint>
#include <vector>

namespace bronze::check {

// The machine IR of a function that returns an object literal of its own
// parameters, `(a, b) => ({x: a, y: b})`, against the properties the standard
// defines on a new object, one after the other.
//
// The runtime builds the object so (runtime/literal.cpp) and remembers its shape
// if that has each key at the slot of its position, a plain property, and no
// other. The code makes the whole object at that shape: a new object of the
// thread's memory, with each value in its slot, and nothing in any other. Or it
// asks the runtime, once, with the values and the keys in order.
struct LiteralProof : OperatorProof {
    bool makes = false;  // the code makes one itself
};
LiteralProof proveCompiledLiteral(const brass::Function& mir, size_t firstSourceParam,
                                  const std::vector<uint32_t>& keys,        // the module's key constants
                                  uint32_t inlineSlots,                     // 0: as many as any object has
                                  uint32_t literal,                         // which of the module's it is
                                  const std::vector<uint32_t>& numberKeys);  // whose slots may take Numbers only

}  // namespace bronze::check
