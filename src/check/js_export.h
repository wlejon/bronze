#pragma once

// A program's functions, the source and what each was lowered to, written out
// for the checker proved in Lean (formal/). It says what the two trees hold and
// nothing of what they mean: that is formal/'s to read (formal/Read.lean).
//
//   (function <name> <source> <compiled>)    one for each compiled function
//   (skipped <name> <why>)                   where the source has something not written out
//
// An atom is digits, a word, or text: `'` and its UTF-16 code units, four hex
// digits each. A Number is `#` and its bits.

#include "ast/ast.h"
#include "il/il.h"

#include <string>

namespace bronze::check {

std::string exportFunctions(const ast::Module& source, const il::Module& lowered);

}  // namespace bronze::check
