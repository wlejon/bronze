#pragma once

#include <string>

#include "runtime/value.h"

namespace bronze::runtime {

// 10.2.9 SetFunctionName for a name only an evaluated key gives: a symbol's is
// "[description]", and an accessor's stands behind `prefix` ("get", "set";
// null for none). The name is an arena string (fn.h). A value that is no
// function, and a key that is neither a string nor a symbol, are left alone.
void rtNameFunctionByKey(Value fn, Value key, const char* prefix);

// `__bronze_name_function(fn, key)`, which lowering calls for the anonymous
// function or class of `{ [key]: function () {} }`. Undefined for any other
// name.
Value rtFunctionNamingIntrinsic(const std::string& name);

}  // namespace bronze::runtime
