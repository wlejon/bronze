#pragma once

#include "check/prove_property_read.h"

#include <brass/mir/function.hpp>

namespace bronze::check {

// The machine IR of a method that uses `super` (13.3.7), against the
// standard's steps: the prototype of the home object is asked for once, and
// the property is that object's, with the method's `this`.
//
// `super.x`: an entry of the read's cell or of the thread's table for the
// prototype's shape and the name answers as prove_property_read.h shows it to,
// or the runtime is asked, once. It writes nothing but its own cell, and there
// only the words of an entry, or none.
//
// The others ask the runtime, once, with what the standard's step is given.
enum class SuperUse {
    Read,           // (this)       super.x
    Write,          // (this, v)    super.x = v
    ComputedRead,   // (this, k)    super[k]
    ComputedWrite,  // (this, k, v) super[k] = v
};
ReadProof proveCompiledSuper(const brass::Function& mir, size_t firstSourceParam, SuperUse use, bool strict);

}  // namespace bronze::check
