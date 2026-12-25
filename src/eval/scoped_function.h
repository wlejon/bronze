#pragma once

#include <span>
#include <string>
#include <string_view>

#include "embed/embed.h"
#include "eval/eval.h"

namespace bronze::eval {

// `function name(params) { body }` with `scopes` as its scope chain, the
// outermost first and the global scope around them: a name in the body that
// the function does not bind is looked for in each object, the last one
// first, as inside `with` statements. It is what an event handler content
// attribute is compiled to (HTML 8.1.8.1: the document, the form owner, the
// element). An empty `name` makes an anonymous function. A text that is no
// function body or parameter list is a SyntaxError in the result, thrown, and
// nothing of it runs.
BRONZE_EMBED_API embed::CallResult compileScopedFunction(std::string_view name, std::string_view params,
                                                         std::string_view body, std::span<const Value> scopes,
                                                         const EvalOptions& options = {});

}  // namespace bronze::eval
