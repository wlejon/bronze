#pragma once

// Code whose `var`s and functions belong to somebody else: a classic script's
// to the global object (eval/classic_script.cpp), sloppy eval code's to the
// function that called `eval` (parse/eval_scope.h). Its declarations become
// assignments of names the code does not bind, and whoever owns the names
// declares them.

#include <string>
#include <vector>

#include "ast/ast.h"

namespace bronze::ast {

// Every `var` under `stmts`, not in a function inside them, becomes the
// assignment of its initializer, or nothing. The names, each once, in the
// order they are written.
std::vector<std::string> varsToAssignments(std::vector<StmtPtr>& stmts);

// The function a declaration declares, as `({ f: function (...) {...} }).f`,
// taking the declaration's parts: a property definition names the function `f`
// (NamedEvaluation) without binding `f` inside it, so the body's `f` is the
// one outside, as a declaration's is.
ExprPtr declaredFunction(FunctionDecl& decl);

}  // namespace bronze::ast
