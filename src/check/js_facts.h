#pragma once

// What a program's text says as a whole, for the check of its functions
// (js_compare.h).

#include "ast/ast.h"

#include <map>
#include <set>
#include <string>
#include <utility>

namespace bronze::check::js_compare {

struct SourceFacts {
    std::set<std::string> bound;  // every name some scope of it binds
    bool consoleKept = false;     // nothing in it can replace `console`
    // The numbers the program has a `const` of a name for: guesses at what a
    // function takes the name for, which is then asked of the scope that has it.
    std::map<std::string, std::set<double>> numbers;
    // Each getter of an object literal that does nothing but read a property of
    // `this`, and that property.
    std::set<std::pair<std::string, std::string>> forwards;
    std::map<const ast::Node*, std::string> named; // the function each binding made with one is made with, and its name
};

SourceFacts factsOf(const ast::Module& source);

}  // namespace bronze::check::js_compare
