#pragma once

#include "ast/ast.h"
#include "support/diagnostics.h"

namespace bronze {

// The early errors about names declared twice (ECMA-262 14.2.1, 14.3.1.1,
// 14.7.4.1, 14.7.5.1, 14.12.1, 14.15.1, 15.1.1, 15.7.1, 16.1.1, 16.2.1.1):
// two lexical declarations of a name in one scope, a lexical declaration and a
// `var` that reaches its scope, and a parameter list that names one parameter
// twice where that is not allowed. Reports the first and returns false.
//
// Asked of a file as it was written, before anything moves its declarations.
// `moduleCode` makes a function at the top level a lexical declaration. Each
// script of a joined unit (Module::scriptStrictness) has a scope of its own.
//
// The names being known, it also gives a function in a block of sloppy code
// its `var` (block_functions.h). `namesAreOpen` says code the module does not
// hold may read its names.
bool checkRedeclarations(ast::Module& module, bool moduleCode, bool namesAreOpen, DiagnosticSink& diags);

}  // namespace bronze
