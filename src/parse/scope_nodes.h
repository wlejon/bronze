#pragma once

// What with_scope.cpp and eval_code.cpp write into a tree, and the names of
// the constants they keep there, which no source can spell.

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "support/source.h"

namespace bronze::with_scope {

using ast::ExprPtr;
using ast::StmtPtr;
using Statements = std::vector<StmtPtr>;

inline constexpr const char* kObjectPrefix = "withobj.";
inline constexpr const char* kVarsPrefix = "evalvars.";    // a function's variables from eval code
inline constexpr const char* kFramePrefix = "evalframe.";  // the names around eval code
inline constexpr const char* kCaller = "evalcaller.0";     // in eval code, the array it was handed
inline constexpr const char* kAccess = "evalaccess.0";     // and the function in it
inline constexpr const char* kIndex = "eval.index";        // the parameters of such a function
inline constexpr const char* kWrite = "eval.write";
inline constexpr const char* kValue = "with.value";
inline constexpr const char* kHolder = "eval.holder";
inline constexpr const char* kPrivate = "evalprivate.0";   // in eval code, references to its caller's
inline constexpr const char* kSuper = "evalsuper.0";       // private names, and through its `super`
inline constexpr size_t kThisIndex = 0;
inline constexpr size_t kNewTargetIndex = 1;
inline constexpr size_t kSuperIndex = 2;
inline constexpr size_t kSuperCallIndex = 3;
inline constexpr size_t kFirstPrivate = 4;  // and after them the names in scope

inline bool hasPrefix(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

template <typename T>
std::unique_ptr<T> node(Span span) {
    auto n = std::make_unique<T>();
    n->span = span;
    return n;
}

inline ExprPtr ident(const std::string& name, Span span) {
    auto id = node<ast::Ident>(span);
    id->name = name;
    return id;
}

inline ExprPtr text(const std::string& value, Span span) {
    auto lit = node<ast::StringLit>(span);
    lit->value = value;
    return lit;
}

inline ExprPtr number(size_t value, Span span) {
    auto lit = node<ast::NumberLit>(span);
    lit->value = static_cast<double>(value);
    return lit;
}

inline ExprPtr boolean(bool value, Span span) {
    auto lit = node<ast::BoolLit>(span);
    lit->value = value;
    return lit;
}

inline ExprPtr member(ExprPtr object, const std::string& name, Span span) {
    auto m = node<ast::MemberAccess>(span);
    m->object = std::move(object);
    m->property = name;
    return m;
}

inline ExprPtr binary(ast::BinaryOp op, ExprPtr lhs, ExprPtr rhs, Span span) {
    auto b = node<ast::Binary>(span);
    b->op = op;
    b->lhs = std::move(lhs);
    b->rhs = std::move(rhs);
    b->parenthesized = true;
    return b;
}

inline ExprPtr choose(ExprPtr condition, ExprPtr then, ExprPtr otherwise, Span span) {
    auto t = node<ast::Ternary>(span);
    t->condition = std::move(condition);
    t->thenExpr = std::move(then);
    t->elseExpr = std::move(otherwise);
    t->parenthesized = true;
    return t;
}

template <typename... Args>
ExprPtr call(ExprPtr callee, Span span, Args... args) {
    auto c = node<ast::Call>(span);
    c->callee = std::move(callee);
    (c->args.push_back(std::move(args)), ...);
    return c;
}

inline StmtPtr statement(ExprPtr e, Span span) {
    auto s = node<ast::ExprStmt>(span);
    s->expr = std::move(e);
    return s;
}

// One that stands for a declaration (ast::ExprStmt::declares).
inline StmtPtr declaring(ExprPtr e, Span span) {
    auto s = node<ast::ExprStmt>(span);
    s->expr = std::move(e);
    s->declares = true;
    return s;
}

inline StmtPtr returning(ExprPtr e, Span span) {
    auto s = node<ast::ReturnStmt>(span);
    s->value = std::move(e);
    return s;
}

inline StmtPtr constant(const std::string& name, ExprPtr value, Span span) {
    auto decl = node<ast::VarDecl>(span);
    decl->isConst = true;
    decl->name = name;
    decl->init = std::move(value);
    return decl;
}

// `{ __proto__: null }`
inline std::unique_ptr<ast::ObjectLit> bareObject(Span span) {
    auto object = node<ast::ObjectLit>(span);
    ast::ObjectProp proto;
    proto.key = "__proto__";
    proto.value = node<ast::NullLit>(span);
    object->props.push_back(std::move(proto));
    return object;
}

}  // namespace bronze::with_scope
