#pragma once

#include <vector>

#include "il/il.h"
#include "opt/core/uses.h"

namespace bronze::opt {

// A value that code cut out of `fn` can make again rather than be given: a
// constant, the box of one, or the module's environment, which the backend
// reads where it is kept and holds in no value (the top level made it). The
// instructions, in order; none for any other value.
std::vector<il::Instruction> remadeValue(const il::Function& fn, const DefUse& defs, ValueId v);

}  // namespace bronze::opt
