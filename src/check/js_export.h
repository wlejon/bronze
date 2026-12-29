#pragma once

// A program's functions, the source and what each was lowered to, written out
// for the checker proved in Lean (formal/). It says what the two trees hold and
// nothing of what they mean: that is formal/'s to read (formal/Js/Read.lean).
//
//   (bound <name> ...)        every name that something in the program binds
//   (module <slots>)          how many slots the module's own record has
//   (function <index> <maker> <kind> <name> <source> <compiled> (<hint> ...) (<unmade> ...))
//   (skipped <index> <maker> <kind> <name> <why> (<hint> ...) (<unmade> ...))
//                             where the source has something not written out
//
// The index is that of the compiled function, which the source has as
// `(function <index>)` where it makes it. The maker is the index of the
// function that makes it, `none`, or `top` for the program's top level. The
// kind is `plain`, or `class` or `extending` for a class's constructor. A hint
// is what js_compare found of a name of a scope around the function: whether it
// is asked for having a value, whether it is written, and where compiled code
// has it. An unmade one is a function that compiled code makes no object of:
// its index, and the block and the instruction before which the source does.
//
// An atom is digits, a word, or text: `'` and its UTF-16 code units, four hex
// digits each. A Number is `#` and its bits.

#include "ast/ast.h"
#include "il/il.h"

#include <string>

namespace bronze::check {

std::string exportFunctions(const ast::Module& source, const il::Module& lowered);

// A classic script by itself, only parsed, for the definition in formal/ to run:
//
//   (script <path> <strict or sloppy> (<function> ...) (<statement> ...))
//   (unwritten <path> <strict or sloppy> <why>)   it has something not written out
//   (refused <path> <strict or sloppy>)           it is no script
std::string exportScript(const std::string& path, const std::string& source, bool strict);

}  // namespace bronze::check
