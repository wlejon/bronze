#pragma once

// The functions that a list of statements declares and nothing in it speaks of
// until later.
//
// The standard makes them as the list is entered (10.2.11, 14.2.3). Until a
// statement has the name of one in it, or of one that has its name in turn,
// nothing can have it, call it or tell whether it was made. By that statement
// the bindings it uses may have been given their values, which is what compiled
// code goes by where it reads one without asking.

#include "ast/ast.h"
#include "il/il.h"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace bronze::check {

// Of each statement, the functions of the list that it is the first to reach,
// as they are declared; only those that reach a `let`, `const` or class of the
// list themselves.
std::map<const ast::Stmt*, std::vector<const ast::FunctionDecl*>> reachedFirstBy(const std::vector<ast::StmtPtr>& list);

// A block and an instruction in it.
using Spot = std::pair<il::BlockId, size_t>;

// Before which instruction of `fn` the function `made` would be made then:
// `found` is where the ways through `fn` were when the source came to that
// statement, and what is kept in a scope after that belongs to the statement
// before. None where the ways do not meet.
std::optional<Spot> spotOf(const il::Function& fn, uint32_t made, const std::set<Spot>& found);

}  // namespace bronze::check
