#pragma once

#include <functional>
#include <string>
#include <vector>

#include "ast/ast.h"

namespace bronze::modules {

// A name a program can spell: not one of the parser's own (`*x*`, `%f0`,
// `console.log`), nor a private name.
bool isPlainIdentifier(const std::string& name);

// What one expression reads and writes, as source text: names, and member
// paths with nothing called in them. Not inside nested functions, and not the
// callee of a call. `known` says whether a name is one of the program's own,
// which leaves out `Math` and the rest of the globals.
void collectPaths(const ast::Expr* expr, const std::function<bool(const std::string&)>& known,
                  std::vector<std::string>& reads, std::vector<std::string>& writes);

void addPath(std::vector<std::string>& out, const std::string& path);

}  // namespace bronze::modules
