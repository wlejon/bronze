#pragma once

#include <cstddef>
#include <functional>

namespace bronze::check {

// Runs `fn` to its end on a thread of its own whose stack is `bytes`, and
// rethrows what it throws. The symbolic evaluator follows each path in a
// call of its own; a long module init nests thousands deep, past what a
// caller's stack (1 MB on a Windows thread by default) holds. Where no such
// thread can be made, `fn` runs here.
void runOnStack(std::size_t bytes, const std::function<void()>& fn);

}  // namespace bronze::check
