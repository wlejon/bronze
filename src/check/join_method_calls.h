#pragma once

#include "il/il.h"

namespace bronze::check {

// `o.m(a)` whose arguments are more than values is lowered as the standard
// evaluates it, the read of `m`, the arguments, the call of what was read
// (lower/lower_call.cpp). The provers here follow a method by its name, at its
// call: where nothing between the read and the call calls anything or writes to
// what there was before, the two are one `method.call` again. Where something
// does, the call is of a value read earlier, and is left as it is.
void joinMethodCalls(il::Module& mod);

}  // namespace bronze::check
