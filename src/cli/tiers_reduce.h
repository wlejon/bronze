#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

// Delta debugging: the smallest part of something for which a test still
// holds, found by taking parts away. The test holds for the whole, and is
// asked again and again; one that has run out of time answers false.
namespace bronze::cli {

// The kept ones of 0..count-1, ascending. None can be left out by itself.
std::vector<size_t> reduceList(size_t count, const std::function<bool(const std::vector<size_t>&)>& holds);

// The same of the lines of a script: runs of lines, whole bracketed blocks,
// and the first and last line of a block around what is in it.
std::string reduceLines(const std::string& text, const std::function<bool(const std::string&)>& holds);

}  // namespace bronze::cli
