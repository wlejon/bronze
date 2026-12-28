#pragma once

#include <vector>

#include "ast/ast.h"

namespace bronze {

// A plain function declaration written in a block of sloppy code, and the
// statement list it stands in.
struct BlockFunction {
    ast::FunctionDecl* fn = nullptr;
    const std::vector<ast::StmtPtr>* list = nullptr;
};

// ECMA-262 B.3.2: sloppy code gives such a function a second binding, a `var`
// of the enclosing function or script, which takes the function's value when
// control reaches the declaration. The block's own binding is untouched, so
//
//     if (c) { function f() {} }     becomes     var f;
//                                                { const set = (v) => { f = v; };
//                                                  if (c) { function f() {} set(f); } }
//
// with `set` a name no source can spell, written where `f` is still the
// `var`'s.
//
// `functions` are the ones the annex allows it for: a `var` of the name in the
// declaration's place would be no early error, and no parameter has the name.
void hoistBlockFunctions(ast::Module& module, const std::vector<BlockFunction>& functions);

// Those of `functions` whose name the function body `body` mentions outside the
// list that declares it. For the others the second binding is one nothing
// reads.
void keepMentionedOutside(std::vector<ast::StmtPtr>& body, std::vector<BlockFunction>& functions);

}  // namespace bronze
