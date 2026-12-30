#pragma once

#include <string>

#include "runtime/value.h"

namespace bronze::runtime {

// What the names inside a `with` statement ask of its object (parse/with_scope.h
// writes the calls), resolved as the module registry's intrinsics are
// (module_registry.h). Undefined for any other name.
//
//   __bronze_with_object(v)            14.11.2: ToObject, a TypeError for
//                                      undefined and null
//   __bronze_with_has(o, "x")          9.1.1.2.1 HasBinding: `x in o`, unless
//                                      o[Symbol.unscopables].x is true
//   __bronze_with_find("x", o1, o2)    the first of them that has it, or
//                                      undefined
//   __bronze_with_kept(o, "x")         o, which strict code asks for the
//                                      property again: a ReferenceError if
//                                      it went since it was found
//   __bronze_with_bind(o, f)          f with `this` bound to o; f itself when
//                                      o is undefined or f is no function
Value rtWithIntrinsic(const std::string& name);

}  // namespace bronze::runtime
