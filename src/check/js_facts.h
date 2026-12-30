#pragma once

// What a program's text says as a whole, for the check of its functions
// (js_compare.h).

#include "ast/ast.h"

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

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
    // The elements of the classes each function and each class is written in, the innermost last.
    std::map<const ast::Node*, std::vector<const std::vector<ast::ClassMethod>*>> classes;
    // The elements of the class whose constructor each arrow is written in, and those of every class that has a `super()` in one.
    std::map<const ast::Node*, const std::vector<ast::ClassMethod>*> constructs;
    std::set<const std::vector<ast::ClassMethod>*> constructedInArrows;
    std::map<const ast::Node*, std::string> named; // the function each binding made with one is made with, and its name
};

SourceFacts factsOf(const ast::Module& source);

// Whether the value of a field uses a name that the constructor may bind around where fields are made, which is not the one that is meant.
bool constructorHides(const std::vector<ast::ClassMethod>& elements, bool extends);
inline constexpr const char* kHides = "a field with a name in it that the constructor has too";

}  // namespace bronze::check::js_compare
