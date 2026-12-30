#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

#include "ast/ast.h"
#include "il/il.h"

namespace bronze::check::js_il_detail {

/// A function of the source, however it was written: a declaration at any
/// depth, a function expression, an arrow, a method or an accessor.
struct JsFunction {
    const ast::Node* node = nullptr;
    std::string name;
    const std::vector<ast::Param>* params = nullptr;
    const std::vector<ast::StmtPtr>* body = nullptr;
    bool isAsync = false;
    bool isGenerator = false;
    /// Not a declaration at the module's top level, so a scope around it may
    /// bind any name it reads.
    bool nested = false;
};

JsFunction jsFunctionOf(const ast::FunctionDecl& decl);

/// The functions and classes of a program by the text each is written over, from one walk of it.
struct FunctionsByText {
    struct Written {
        std::vector<JsFunction> found;
        bool classConstructor = false;
        std::unordered_set<const ast::Node*> classes;
    };
    explicit FunctionsByText(const ast::Module& mod);
    std::map<std::array<uint32_t, 3>, Written> at;  // the file, where it begins and where it ends
};

/// The function `ilFn` was lowered from: the one whose source text is exactly
/// the bytes `ilFn` records. A name is no evidence, since several functions
/// may share one. Fails when there is no such function or more than one, for a
/// class constructor (the value of its call is not what its body returns) and
/// for the module's own top-level code.
/// `ofClass`, if given, is set to the class a constructor is of, null for any
/// other function and where there is more than one. `several`, if given, is set
/// to the functions there are where there is more than one.
bool findJsFunction(const ast::Module& mod, const FunctionsByText& all, const il::Function& ilFn,
                    JsFunction& out, std::string& err, const ast::Node** ofClass = nullptr,
                    std::vector<JsFunction>* several = nullptr);
/// The same for one function, which walks the program for it.
bool findJsFunction(const ast::Module& mod, const il::Function& ilFn,
                    JsFunction& out, std::string& err, const ast::Node** ofClass = nullptr,
                    std::vector<JsFunction>* several = nullptr);

/// Every name bound anywhere below the module's top level, and whether the
/// module mentions `eval`, which can bind any other. A name a nested function
/// reads and does not bind is the module's own or the global one for certain
/// only when it is not among these.
struct InnerBindings {
    std::unordered_set<std::string> names;
    bool mentionsEval = false;
};
InnerBindings innerBindings(const ast::Module& mod);
/// Every name that a function, or anything in it, binds.
std::unordered_set<std::string> boundIn(const ast::FunctionExpr& fn);

}  // namespace bronze::check::js_il_detail
