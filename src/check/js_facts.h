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

// What a function, or the top level, is written as
using Body = std::vector<ast::StmtPtr>;

struct SourceFacts {
    std::set<std::string> bound;  // every name some scope of it binds
    bool consoleKept = false;     // nothing in it can replace `console`
    // The numbers a function has a `const` of each name for, outside of those it is around.
    struct Numbers {
        const Body* outer = nullptr;  // the one it is written in
        std::map<std::string, std::set<double>> of;
        std::map<std::string, double> last;  // of each name, the one met last
    };
    std::map<const Body*, Numbers> numbers;
    // Those of the innermost function around `body` that has any for the name:
    // guesses at what `body` takes the name for, which is then asked of the
    // scope that has it. None: null.
    const std::set<double>* numbersAround(const Body* body, const std::string& name) const;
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
