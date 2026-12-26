#pragma once

#include <string>
#include <unordered_set>
#include <vector>

#include "ast/ast.h"

namespace bronze::ast {

// Every name written by an assignment, an update operator or a declaration
// anywhere under `node`, stopping at nested function and class boundaries:
// those write their own scopes. It is what sizes a block-argument SSA join — a
// name left out here is a variable frozen at its pre-loop value on a back edge.
//
// In `ast` rather than in `lower` because two stages need the same answer:
// lowering sizes joins with it, and `getTryAssignedNames` below — which both
// lowering and inference read — is defined in terms of it.
std::unordered_set<std::string> getAssignedNames(const Node& node);
std::unordered_set<std::string> getAssignedNames(const std::vector<StmtPtr>& stmts);

// Every name whose value the exception path of a `try` statement under `stmts`
// may need and an assignment inside that statement may have changed, nested
// functions excluded. The second half of "which bindings cannot live in SSA": a
// handler block is entered from an arbitrary point in the protected region, so
// nothing at IL-construction time knows what such a binding held there, and
// there is no block-argument list to write. Union it with `getCapturedNames`
// and lowering and inference have one answer to that question, which is the
// rule `queries.h` states.
//
// An assignment inside a `try` leaves its name out when no exception path sees
// the binding:
//   - it is declared (`let`, `const`, `class`, a loop's head, the catch
//     parameter) inside the same part of that statement; or
//   - the statement has no `finally`, its catch clause always leaves
//     (`catchAlwaysLeaves`) and does not mention the name, so nothing after a
//     throw reads it.
// Every `try` between the assignment and the declaration is asked.
//
// Name-based like `getCapturedNames`: a name one binding needs is answered for
// every binding of that name. That costs a slot and a load; it can never lose
// a value.
std::unordered_set<std::string> getTryAssignedNames(const std::vector<StmtPtr>& stmts);
std::unordered_set<std::string> getTryAssignedNames(const std::vector<const Stmt*>& stmts);

// Whether what follows `t` is reached only from the end of its `try` block: no
// `finally`, and a catch clause that ends in `return` or `throw` with no
// `break` or `continue` in it.
bool catchAlwaysLeaves(const TryStmt& t);

// The same question asked of a WHOLE LEXICAL SUBTREE — nested functions, class
// bodies and their methods included. `getAssignedNames` stops at a function
// boundary because it sizes an SSA join, which is a fact about one scope's own
// code; this one answers "can anything, anywhere, rebind this name?", which is
// a fact about the scope's whole reach, because a sibling closure written three
// levels down can assign a binding of this scope.
//
// It is deliberately NAME-based and over-approximates in the safe direction: a
// nested scope that declares or assigns its OWN binding of the same name is
// counted too. Every consumer reads a hit as "no claim may be made about this
// name", so a false hit costs an optimisation and can never license a wrong
// one. (Function declarations do not record their own names — being declared
// is not being rebound, and it is the declaration itself that is the claim.)
std::unordered_set<std::string> getDeeplyAssignedNames(const Node& node);
std::unordered_set<std::string> getDeeplyAssignedNames(const std::vector<StmtPtr>& stmts);
std::unordered_set<std::string> getDeeplyAssignedNames(const std::vector<const Stmt*>& stmts);

// `getDeeplyAssignedNames` minus the `var`/`let`/`const` declarations
// themselves: "can anything REBIND this name while a call is in flight?" A
// declaration's initializer is the owning scope's own straight-line code, so
// it cannot run in the middle of a nested function's call; an assignment, an
// update, a destructuring assignment, a for-in/of assignment head, a nested
// function's parameters or a catch parameter can (or shadow, which is counted
// the same way, in the safe direction). This is what licenses hoisting a
// nested function's read of an outer slot above the calls in its body.
std::unordered_set<std::string> getDeeplyReboundNames(const Node& node);
std::unordered_set<std::string> getDeeplyReboundNames(const std::vector<StmtPtr>& stmts);
std::unordered_set<std::string> getDeeplyReboundNames(const std::vector<const Stmt*>& stmts);

}  // namespace bronze::ast
