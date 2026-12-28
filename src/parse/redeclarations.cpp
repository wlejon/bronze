#include "parse/redeclarations.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ast/mutate.h"
#include "parse/block_functions.h"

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
    Redeclarations(DiagnosticSink& diags, bool namesAreOpen) : diags_(diags), namesAreOpen_(namesAreOpen) {}

    bool ok() const { return ok_; }
    // The block functions B.3.2 gives a `var`, once the walk is over.
    const std::vector<BlockFunction>& hoisted() const { return hoisted_; }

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
                popFunction(m.body);
                push(/*isFunction=*/true);
            }
        }
        popFunction(m.body);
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
                    forIn->span, forIn->body);
        } else if (auto* forOf = nodeAs<ForOfStmt*>(s.get())) {
            expr(forOf->iterable);
            forHead(forOf->name, forOf->pattern.get(), forOf->isConst || forOf->isLet, forOf->isVar,
                    forOf->span, forOf->body);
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
        size_t firstCandidate;  // candidates_ before it are of functions around it
    };

    // A function declared in a block of the function being walked, and the
    // depth of the next scope it has to leave.
    struct Candidate {
        BlockFunction function;
        size_t depth;
        bool inOwnBlock = true;
        bool refused = false;
    };

    void push(bool isFunction) { scopes_.push_back(Scope{{}, isFunction, candidates_.size()}); }

    // A candidate leaves the scopes around it one by one, each with every name
    // it declares known by then. The first is its own block's.
    void pop() {
        const size_t depth = scopes_.size();
        for (size_t i = candidates_.size(); i-- > 0 && candidates_[i].depth == depth;) {
            Candidate& c = candidates_[i];
            c.depth = depth - 1;
            if (std::exchange(c.inOwnBlock, false)) continue;
            const auto at = scopes_.back().names.find(c.function.fn->name);
            if (at == scopes_.back().names.end()) continue;
            c.refused = c.refused || at->second == Held::Lexical || at->second == Held::SloppyFunction ||
                        at->second == Held::Parameter;
        }
        scopes_.pop_back();
    }

    // The scope of a function, or of a script, whose statements are `stmts`.
    void popFunction(std::vector<StmtPtr>& stmts) {
        const size_t first = scopes_.back().firstCandidate;
        pop();
        std::vector<BlockFunction> functions;
        for (size_t i = first; i < candidates_.size(); ++i) {
            if (!candidates_[i].refused) functions.push_back(candidates_[i].function);
        }
        candidates_.resize(first);
        if (!ok_) return;
        // Code no walk sees may read the name: another script, an `eval`.
        if (!namesAreOpen_) keepMentionedOutside(stmts, functions);
        hoisted_.insert(hoisted_.end(), functions.begin(), functions.end());
    }

    void statements(std::vector<StmtPtr>& stmts, bool functionTop) {
        for (StmtPtr& s : stmts) {
            if (!ok_) return;
            declareIn(*s, functionTop);
            if (auto* fn = nodeAs<FunctionDecl*>(s.get()); fn && !functionTop && !strict_ && !fn->isGenerator &&
                                                           !fn->isAsync) {
                candidates_.push_back({BlockFunction{fn, &stmts}, scopes_.size()});
            }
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

    void forHead(const std::string& name, BindingPattern* pat, bool isLexical, bool isVar,
                 Span span, std::vector<StmtPtr>& loopBody) {
        push(false);
        if (isLexical || isVar) {
            const Held how = isVar ? Held::Var : Held::Lexical;
            if (pat) bindPattern(*pat, how);
            else hold(name, how, span);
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
        popFunction(stmts);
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
                                         prior == Held::CatchName;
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
    std::vector<Candidate> candidates_;
    std::vector<BlockFunction> hoisted_;
    const bool namesAreOpen_;
    bool ok_ = true;
    bool strict_ = false;
    bool moduleTop_ = false;
    bool uniqueParams_ = false;
};

}  // namespace

bool checkRedeclarations(ast::Module& module, bool moduleCode, bool namesAreOpen, DiagnosticSink& diags) {
    Redeclarations check(diags, namesAreOpen);
    check.module(module, moduleCode);
    if (check.ok()) hoistBlockFunctions(module, check.hoisted());
    return check.ok();
}

}  // namespace bronze
