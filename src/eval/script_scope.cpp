// A classic script's top-level `let`, `const` and `class`, made known to the
// realm's script scope (runtime/script_scope.h), so that a script compiled
// apart from it, an inline handler, `new Function` or an indirect `eval` finds
// them. The bindings stay the unit's own, and what is written here beside them
// is three kinds of call to an intrinsic:
//
//   - at the script's start, the names it declares;
//   - after a `const` or a class, its value. Nothing of the unit is captured
//     by it, so its code is what it would be without;
//   - after a `let` (or a class the script assigns to), a function that reads
//     it and one that writes it. Declarations that follow one another with
//     nothing between them that could look share a pair.

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/queries.h"
#include "ast/ast.h"
#include "eval/eval_internal.h"

namespace bronze::eval::detail {

namespace {

template <typename T>
std::unique_ptr<T> node(Span span) {
    auto n = std::make_unique<T>();
    n->span = span;
    return n;
}

ast::ExprPtr ident(const std::string& name, Span span) {
    auto id = node<ast::Ident>(span);
    id->name = name;
    return id;
}

ast::ExprPtr text(const std::string& s, Span span) {
    auto lit = node<ast::StringLit>(span);
    lit->value = s;
    return lit;
}

ast::ExprPtr number(double value, Span span) {
    auto n = node<ast::NumberLit>(span);
    n->value = value;
    return n;
}

ast::ExprPtr binary(ast::BinaryOp op, ast::ExprPtr lhs, ast::ExprPtr rhs, Span span) {
    auto b = node<ast::Binary>(span);
    b->op = op;
    b->lhs = std::move(lhs);
    b->rhs = std::move(rhs);
    return b;
}

std::string joined(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : ",") + n;
    return out;
}

ast::StmtPtr intrinsic(const char* name, std::vector<ast::ExprPtr> args, Span span) {
    auto c = node<ast::Call>(span);
    c->callee = ident(name, span);
    c->args = std::move(args);
    auto s = node<ast::ExprStmt>(span);
    s->expr = std::move(c);
    s->declares = true;
    return s;
}

// `(i[, v]) => i === 0 ? a : i === 1 ? b : c`, each name read, or assigned `v`.
ast::ExprPtr accessor(const std::vector<std::string>& names, bool write, Span span) {
    const std::string index = "__bronze_i", value = "__bronze_v";
    ast::ExprPtr choice;
    for (size_t k = names.size(); k-- > 0;) {
        ast::ExprPtr one = ident(names[k], span);
        if (write) one = binary(ast::BinaryOp::Assign, std::move(one), ident(value, span), span);
        if (!choice) {
            choice = std::move(one);
            continue;
        }
        auto t = node<ast::Ternary>(span);
        t->condition = binary(ast::BinaryOp::StrictEq, ident(index, span), number(static_cast<double>(k), span), span);
        t->thenExpr = std::move(one);
        t->elseExpr = std::move(choice);
        choice = std::move(t);
    }
    auto fn = node<ast::FunctionExpr>(span);
    fn->isArrow = true;
    fn->kind = ast::FunctionKind::Arrow;
    for (const std::string& p : {index, value}) {
        if (p == value && !write) break;
        ast::Param param;
        param.name = p;
        param.span = span;
        fn->params.push_back(std::move(param));
    }
    auto ret = node<ast::ReturnStmt>(span);
    ret->value = std::move(choice);
    fn->body.push_back(std::move(ret));
    return fn;
}

// An initializer that runs no code of the program's or a host's, during which
// a name declared above could be looked for.
bool runsNothing(const ast::Expr* e) {
    return !e || ast::exactAs<const ast::NumberLit*>(e) || ast::exactAs<const ast::StringLit*>(e) ||
           ast::exactAs<const ast::BoolLit*>(e) || ast::exactAs<const ast::NullLit*>(e) ||
           ast::exactAs<const ast::UndefinedLit*>(e) || ast::exactAs<const ast::FunctionExpr*>(e);
}

constexpr size_t kMostPerPair = 16;

}  // namespace

// The names a program can write, not the ones the parser makes up.
static bool isScriptScopeName(const std::string& name) {
    return !name.empty() && name.find('.') == std::string::npos;
}

ast::StmtPtr declareScriptNames(const std::vector<std::string>& lexical, const std::vector<std::string>& vars,
                                Span span) {
    std::vector<ast::ExprPtr> args;
    args.push_back(text(joined(lexical), span));
    args.push_back(text(joined(vars), span));
    return intrinsic("__bronze_script_declare", std::move(args), span);
}

std::vector<std::string> lexicalNames(const ast::Stmt& s) {
    std::vector<std::string> out;
    if (const auto* vd = ast::exactAs<const ast::VarDecl*>(&s); vd && !vd->isVar) {
        if (vd->pattern) out = ast::patternBoundNames(*vd->pattern);
        else out.push_back(vd->name);
    } else if (const auto* cd = ast::exactAs<const ast::ClassDecl*>(&s)) {
        out.push_back(cd->name);
    }
    out.erase(std::remove_if(out.begin(), out.end(), [](const std::string& n) { return !isScriptScopeName(n); }), out.end());
    return out;
}

void publishScriptNames(std::vector<ast::StmtPtr>& script, const std::unordered_set<std::string>& reassigned) {
    std::vector<ast::StmtPtr> out;
    std::vector<std::string> pending;
    Span at{};
    const auto flush = [&] {
        if (pending.empty()) return;
        std::vector<ast::ExprPtr> args;
        args.push_back(text(joined(pending), at));
        args.push_back(accessor(pending, false, at));
        args.push_back(accessor(pending, true, at));
        out.push_back(intrinsic("__bronze_script_let", std::move(args), at));
        pending.clear();
    };
    for (ast::StmtPtr& s : script) {
        const std::vector<std::string> names = lexicalNames(*s);
        const auto* vd = ast::exactAs<const ast::VarDecl*>(s.get());
        if (names.empty() || !vd || !runsNothing(vd->init.get()) || pending.size() >= kMostPerPair) flush();
        at = s->span;
        const bool constant = vd ? vd->isConst : !names.empty() && !reassigned.count(names[0]);
        out.push_back(std::move(s));
        if (names.empty()) continue;
        if (!constant) {
            pending.insert(pending.end(), names.begin(), names.end());
            continue;
        }
        std::vector<ast::ExprPtr> args;
        args.push_back(text(joined(names), at));
        for (const std::string& n : names) args.push_back(ident(n, at));
        out.push_back(intrinsic("__bronze_script_const", std::move(args), at));
    }
    flush();
    script = std::move(out);
}

}  // namespace bronze::eval::detail
