#pragma once

#include <string>
#include <string_view>

namespace bronze {

// `raw` with its character references resolved: `&amp;`, `&#38;`, `&#x26;`.
// One that names nothing stays as written.
std::string decodeJsxEntities(std::string_view raw);

// The string a run of JSX text contributes: lines are trimmed where they meet
// a line break, blank ones vanish, and the rest join with one space. Empty
// when the text is only whitespace holding a line break.
std::string cleanJsxText(std::string_view raw);

// A quoted attribute value's string, quotes excluded: entities resolved, and
// each line break with the indentation after it one space.
std::string cleanJsxAttribute(std::string_view raw);

}  // namespace bronze
