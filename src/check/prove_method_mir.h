#pragma once

#include "check/prove_property_read.h"

#include <brass/mir/function.hpp>

namespace bronze::check {

// The machine IR of `(o, a, ...) => o.m(a, ...)`, against the standard's steps
// (13.3.6.1, with arguments whose evaluation does nothing): the function read
// is called once, with `o` as this and the arguments in order, and what it
// answers is the answer.
//
// The code finds the function in the site's words, in the thread's table of
// named properties, or by asking the runtime (bronze_call_method), once. What
// an entry of the table says is what prove_property_read.h shows. What the
// site's words say is their contract (abi/bronze_abi_layout.h, "the
// METHOD-CALL site"), form by form: which function a receiver that matches has
// for the name. A cached form is therefore only ever used for the receivers
// and in the state the contract speaks of.
ReadProof proveCompiledMethodCall(const brass::Function& mir, size_t firstSourceParam, uint32_t argc);

}  // namespace bronze::check
