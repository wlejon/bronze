#include "parse/redeclarations.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ast/mutate.h"

namespace bronze {

namespace {

using namespace ast;

// How a scope holds a name. A `var` is recorded in every scope between its
// statement and its function, since a lexical declaration in any of them is an
// error whichever is written first.
enum class Held : uint8_t {
    Var,
    Parameter,      // a function's; only a lexical declaration conflicts
    CatchName,      // `catch (e)`: `var e` inside is allowed (B.3.4)
    SloppyFunction, // in a block of sloppy code: may be written again (B.3.2.4)
    Lexical,
};

class Redeclarations final : public Mutator {
public:
    explicit Redeclarations(DiagnosticSink& diags) : diags_(diags) {}

    bool ok() const { return ok_; }

    void module(Module& m, bool moduleCode) {
        strict_ = m.strict;
        moduleTop_ = moduleCode;
        push(/*isFunction=*/true);
        size_t script = 0;
        for (StmtPtr& s : m.body) {
            if (!ok_) break;
            declareIn(*s, /*functionTop=*/true);
            stmt(s);
            if (script < m.scriptStrictness.size() && m.scriptStrictness[script].first == s.get()) {
                strict_ = m.scriptStrictness[script++].second;
                pop();
                push(/*isFunction=*/true);
            }
        }
        pop();
    }

    void expr(ExprPtr& e) override {
        if (ok_) Mutator::expr(e);
    }

    void list(std::vector<StmtPtr>& stmts) override {
        push(/*isFunction=*/false);
        statements(stmts, /*functionTop=*/false);
        pop();
    }

    void stmt(StmtPtr& s) override {
        if (!ok_ || !s) return;
        if (auto* loop = nodeAs<ForStmt*>(s.get())) {
            push(false);
            statements(loop->init, false);
            expr(loop->condition);
            expr(loop->update);
            list(loop->body);
            pop();
        } else if (auto* forIn = nodeAs<ForInStmt*>(s.get())) {
            expr(forIn->object);
            forHead(forIn->name, forIn->pattern.get(), forIn->isConst || forIn->isLet, forIn->isVar,
                    /*isOf=*/false, forIn->span, forIn->body);
        } else if (auto* forOf = nodeAs<ForOfStmt*>(s.get())) {
            expr(forOf->iterable);
            forHead(forOf->name, forOf->pattern.get(), forOf->isConst || forOf->isLet, forOf->isVar,
                    /*isOf=*/true, forOf->span, forOf->body);
        } else if (auto* sw = nodeAs<SwitchStmt*>(s.get())) {
            expr(sw->discriminant);
            push(false);  // one scope for all the clauses
            for (SwitchCase& clause : sw->cases) {
                expr(clause.test);
                statements(clause.body, false);
            }
            pop();
        } else if (auto* attempt = nodeAs<TryStmt*>(s.get())) {
            list(attempt->body);
            push(false);
            if (attempt->catchPattern) {
                bindPattern(*attempt->catchPattern, Held::Lexical);
                pattern(*attempt->catchPattern);
            } else if (!attempt->catchName.empty()) {
                hold(attempt->catchName, Held::CatchName, attempt->span);
            }
            statements(attempt->catchBody, false);
            pop();
            list(attempt->finallyBody);
        } else {
            children(*s);
        }
    }

    void function(FunctionExpr& fn) override {
        const bool unique = fn.isArrow || fn.kind != FunctionKind::Normal;
        body(fn.params, fn.body, fn.strict, unique);
    }
    void function(FunctionDecl& fn) override { body(fn.params, fn.body, fn.strict, false); }

private:
    struct Scope {
        std::unordered_map<std::string_view, Held> names;
        bool isFunction;
    };

    void push(bool isFunction) { scopes_.push_back(Scope{{}, isFunction}); }
    void pop() { scopes_.pop_back(); }

    void statements(std::vector<StmtPtr>& stmts, bool functionTop) {
        for (StmtPtr& s : stmts) {
            if (!ok_) return;
            declareIn(*s, functionTop);
            stmt(s);
        }
    }

    // What one statement of a list declares in the list's scope.
    void declareIn(Stmt& s, bool functionTop) {
        if (auto* decl = nodeAs<VarDecl*>(&s)) {
            const Held how = decl->isVar ? Held::Var : Held::Lexical;
            if (decl->pattern) bindPattern(*decl->pattern, how);
            else hold(decl->name, how, decl->span);
        } else if (auto* cls = nodeAs<ClassDecl*>(&s)) {
            hold(cls->name, Held::Lexical, cls->span);
        } else if (auto* fn = nodeAs<FunctionDecl*>(&s)) {
            if (functionTop && !(moduleTop_ && scopes_.size() == 1)) {
                hold(fn->name, Held::Var, fn->span);
            } else {
                const bool plain = !fn->isGenerator && !fn->isAsync;
                hold(fn->name, plain && !strict_ ? Held::SloppyFunction : Held::Lexical, fn->span);
            }
        } else if (auto* import = nodeAs<ImportDecl*>(&s)) {
            for (const ImportSpecifier& spec : import->specifiers) {
                hold(spec.local, Held::Lexical, spec.span);
            }
        }
    }

    void forHead(const std::string& name, BindingPattern* pat, bool isLexical, bool isVar, bool isOf,
                 Span span, std::vector<StmtPtr>& loopBody) {
        push(false);
        if (isLexical || isVar) {
            const Held how = isVar ? Held::Var : Held::Lexical;
            forOfVar_ = isVar && isOf;
            if (pat) bindPattern(*pat, how);
            else hold(name, how, span);
            forOfVar_ = false;
        }
        if (pat) pattern(*pat);
        list(loopBody);
        pop();
    }

    void bindPattern(const BindingPattern& pat, Held how) {
        for (const PatternElement& e : pat.elements) {
            if (e.pattern) bindPattern(*e.pattern, how);
            else if (!e.name.empty()) hold(e.name, how, e.span);
        }
    }

    // `function f(a, a) {}` is sloppy code's to write, and its `a` is the last
    // one. No name reaches the argument at an earlier position (10.2.11 step
    // 24 binds left to right into one binding), so it gets a name no source
    // can spell, and nothing after the parser meets two of one name. After
    // the scope is popped: its names are views of these strings.
    static void nameUnreachable(std::vector<Param>& list) {
        for (size_t i = 0; i < list.size(); ++i) {
            for (size_t later = i + 1; later < list.size(); ++later) {
                if (list[later].name != list[i].name) continue;
                list[i].name = "*param" + std::to_string(i) + "*";
                break;
            }
        }
    }

    void body(std::vector<Param>& list, std::vector<StmtPtr>& stmts, bool strict, bool unique) {
        const bool savedStrict = strict_;
        strict_ = strict;
        push(/*isFunction=*/true);
        for (const Param& p : list) unique = unique || p.pattern || p.defaultValue || p.isRest;
        uniqueParams_ = unique;
        for (const Param& p : list) {
            if (p.pattern) bindPattern(*p.pattern, Held::Parameter);
            else if (!p.name.empty()) hold(p.name, Held::Parameter, p.span);
        }
        params(list);
        statements(stmts, /*functionTop=*/true);
        pop();
        if (!unique && !strict && ok_) nameUnreachable(list);
        strict_ = savedStrict;
    }

    void hold(std::string_view name, Held how, Span span) {
        if (!ok_ || name.empty()) return;
        if (how == Held::Var) {
            for (size_t i = scopes_.size(); i-- > 0;) {
                const auto [at, added] = scopes_[i].names.try_emplace(name, Held::Var);
                if (!added) {
                    const Held prior = at->second;
                    const bool allowed = prior == Held::Var || prior == Held::Parameter ||
                                         (prior == Held::CatchName && !forOfVar_);
                    if (!allowed) return fail(name, span);
                }
                if (scopes_[i].isFunction) return;
            }
            return;
        }
        if (how == Held::Lexical && name == "let") {
            diags_.error(span, "'let' may not be the name a let or const declares (ECMA-262 14.3.1.1)");
            ok_ = false;
            return;
        }
        const auto [at, added] = scopes_.back().names.try_emplace(name, how);
        if (added) return;
        const Held prior = at->second;
        if (how == Held::Parameter && prior == Held::Parameter && !uniqueParams_) return;
        if (how == Held::SloppyFunction && prior == Held::SloppyFunction) return;
        fail(name, span);
    }

    void fail(std::string_view name, Span span) {
        diags_.error(span, "Identifier '" + std::string(name) + "' has already been declared");
        ok_ = false;
    }

    DiagnosticSink& diags_;
    std::vector<Scope> scopes_;
    bool ok_ = true;
    bool strict_ = false;
    bool moduleTop_ = false;
    bool forOfVar_ = false;
    bool uniqueParams_ = false;
};

}  // namespace

bool checkRedeclarations(ast::Module& module, bool moduleCode, DiagnosticSink& diags) {
    Redeclarations check(diags);
    check.module(module, moduleCode);
    return check.ok();
}

}  // namespace bronze
