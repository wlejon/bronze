#pragma once

// Loops of a coroutine body that never suspend, made functions of their own.
//
// The body of an async function or a generator holds no resume points
// (il/resume_rules.h), so nothing in it is speculated on: a loop there runs as
// generic code however hot it is. A loop without a suspension needs none of
// what makes the body special. Moved into an ordinary function that the body
// calls, it is harvested, speculated, entered at its header when it gets hot
// and run in lanes as any other.
//
// The function takes what the loop reads and returns what is read of it
// afterwards: nothing, the one value, or a record of them and of the way the
// loop was left. Its frame stands for the body's in a stack trace
// (BRONZE_FN_DESC_PART).

#include <cstddef>

#include "il/il.h"

namespace bronze::opt {

/// Moves the outermost such loops of every coroutine body into functions
/// appended to the module. How many it moved.
size_t outlineCoroutineLoops(il::Module& module);

}  // namespace bronze::opt
