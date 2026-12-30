#pragma once

// Functions that formal/ lowered from the source (formal/Js/Simple.lean, written
// by formal/Js/Write.lean), read into the module they were written for: each
// takes the place of what the function was compiled to.
//
//   (lowered <index> <compiled>) ...     as js_export.h has a compiled function
//
// Nothing is taken on trust here: the module that comes of it is for the IL
// verifier to pass, and for `exportFunctions` to write out again, to be proved
// the same as the source as any other is.

#include "il/il.h"

#include <string>
#include <string_view>
#include <vector>

namespace bronze::check {

// Why it could not be read, or nothing. The module is of no use then.
std::string importFunctions(std::string_view text, il::Module& module);

// The parts of a file of several programs, each after a line `(program)`.
std::vector<std::string_view> importedPrograms(std::string_view text);

}  // namespace bronze::check
