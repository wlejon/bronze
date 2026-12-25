#pragma once

#include <type_traits>
#include <vector>

#include "ast/ast.h"

namespace bronze::ast {

// exactAs over a tree being changed: `P` is a pointer to a node class.
template <typename P>
inline P nodeAs(Node* n) noexcept {
    using T = std::remove_pointer_t<P>;
    return const_cast<T*>(exactAs<const T*>(n));
}

// A walk that may replace what it visits. `expr` and `stmt` are given the
// owning pointer of each node; the default of each goes on to the node's
// children, in evaluation order. An override that wants a node's children
// visited calls `children`.
class Mutator {
public:
    virtual ~Mutator() = default;

    virtual void expr(ExprPtr& e);
    virtual void stmt(StmtPtr& s);
    // A statement list: a block's, a body's, a clause's.
    virtual void list(std::vector<StmtPtr>& stmts);
    // A function's parameters and body, wherever a function is written.
    virtual void function(FunctionExpr& fn);
    virtual void function(FunctionDecl& fn);
    // One element of a binding or assignment pattern.
    virtual void element(PatternElement& element);

protected:
    void children(Expr& e);
    void children(Stmt& s);
    void children(ClassMethod& method);
    void params(std::vector<Param>& params);
    void pattern(BindingPattern& pattern);
};

}  // namespace bronze::ast
