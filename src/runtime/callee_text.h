#pragma once

#include <string>
#include <string_view>

#include "runtime/value.h"

namespace bronze::runtime {

// What kind of value `v` is, for an error's text.
const char* valueKindName(Value v);

// The TypeError of a call or a `new` that generated code made of something else, naming it as the source does:
// "world.setPos is not a function". For the entries only generated code calls: the name is read off the source at
// the innermost JS frame, which for a call made in C++ is at another call. Without the source's text it says the
// value's kind.
Value rtThrowNotCallable(Value callee);
Value rtThrowNotConstructor(Value callee);
// The same of what generated code iterates ("o.list is not iterable") or takes apart: null or undefined, by an object
// pattern ("Cannot destructure 'o.size' as it is undefined.").
Value rtThrowNotIterable(Value source);
Value rtThrowNotDestructurable(Value source);

// The callee written at `at` in `text`, where a call's position is: its member's name, or where the callee starts;
// of a `new` the keyword. Empty when what is there is no plain chain of names and indexes.
std::string calleeTextAt(std::string_view text, size_t at, bool construct);
// The whole expression at `at`, if it is such a chain or a call of one; the position is its last member's name, or its start.
std::string sourceTextAt(std::string_view text, size_t at);

}  // namespace bronze::runtime
