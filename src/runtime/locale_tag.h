#pragma once

// Locale identifiers as ECMA-402 6.2 has them: BCP 47 language tags, checked
// for form and written in their usual case.

#include <string>
#include <string_view>
#include <vector>

#include "runtime/value.h"

namespace bronze::runtime {

// `tag` in its usual case ("EN-latn-us" is "en-Latn-US"); false when it is not
// a well-formed identifier.
bool canonicalLocaleTag(std::string_view tag, std::string& out);

// 9.2.1 CanonicalizeLocaleList: the locales an `Intl` argument names, each
// once. Throws a TypeError or a RangeError. Runs user code.
std::vector<std::string> rtCanonicalLocaleList(Value locales);

// They as an Array of strings.
Value rtLocaleArray(const std::vector<std::string>& tags);

}  // namespace bronze::runtime
