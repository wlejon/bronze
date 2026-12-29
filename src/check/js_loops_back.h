#pragma once

// The loops of coroutine bodies that are compiled as functions of their own
// (opt/core/outline_loops.h), put back where they are called, so that a body is
// one function beside its source (js_compare.h). It is the IL's own meaning of a
// call that is written out, whatever the pass that made it had in mind: what is
// compared after is what the two functions do together.

#include "il/il.h"

#include <optional>

namespace bronze::check {

// The module with every such function in the place of its one call, and left
// without code. One that is called from more than one place, or that is entered
// with other than what its parameters are, stays. None if there is none to move.
std::optional<il::Module> withLoopsBack(const il::Module& module);

}  // namespace bronze::check
