#include "modules/instrument.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/ast.h"
#include "ast/mutate.h"
#include "ast/queries.h"
#include "modules/instrument_paths.h"
#include "parse/with_scope.h"

namespace bronze::modules {

namespace {

using ast::nodeAs;
using Statements = std::vector<ast::StmtPtr>;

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

std::unique_ptr<ast::NumberLit> numberLit(double value, Span span) {
    auto n = node<ast::NumberLit>(span);
    n->value = value;
    return n;
}

// `%debugger.<method>(args)`
template <typename... Args>
ast::ExprPtr helper(const char* method, Span span, Args... args) {
    auto m = node<ast::MemberAccess>(span);
    m->object = ident(kDebuggerGlobal, span);
    m->property = method;
    auto call = node<ast::Call>(span);
    call->callee = std::move(m);
    (call->args.push_back(std::move(args)), ...);
    return call;
}

ast::ExprPtr binary(ast::BinaryOp op, ast::ExprPtr lhs, ast::ExprPtr rhs, Span span) {
    auto b = node<ast::Binary>(span);
    b->op = op;
    b->lhs = std::move(lhs);
    b->rhs = std::move(rhs);
    return b;
}

ast::StmtPtr exprStmt(ast::ExprPtr e, Span span) {
    auto s = node<ast::ExprStmt>(span);
    s->expr = std::move(e);
    return s;
}

ast::StmtPtr returned(ast::ExprPtr e, Span span) {
    auto s = node<ast::ReturnStmt>(span);
    s->value = std::move(e);
    return s;
}

ast::StmtPtr declare(const std::string& name, ast::ExprPtr init, bool isVar, Span span) {
    auto d = node<ast::VarDecl>(span);
    d->name = name;
    d->isConst = !isVar;
    d->isVar = isVar;
    d->init = std::move(init);
    return d;
}

ast::Param parameter(const std::string& name, Span span) {
    ast::Param p;
    p.name = name;
    p.span = span;
    return p;
}

// A node the parser made up has no place in the text to stop at.
bool isReal(Span span) { return span.begin != 0 || span.end != 0; }

bool isDirective(const ast::Stmt* s) {
    const auto* e = ast::exactAs<const ast::ExprStmt*>(s);
    return e && ast::exactAs<const ast::StringLit*>(e->expr.get());
}

bool isJump(const ast::Stmt* s) {
    return ast::exactAs<const ast::ReturnStmt*>(s) || ast::exactAs<const ast::ThrowStmt*>(s);
}

bool isUserName(const std::string& name) {
    return isPlainIdentifier(name) && name != "default" && name != "undefined";
}

// A function's statements move into a block, where a function declaration would
// shadow a `var` of its name instead of sharing its binding. Such a
// declaration becomes that `var`, initialized before anything runs.
void joinFunctionsToVars(Statements& body) {
    const auto hoisted = ast::getHoistedVarDeclarations(body);
    if (hoisted.empty()) return;
    const std::set<std::string> vars(hoisted.begin(), hoisted.end());
    Statements first;
    Statements rest;
    for (auto& s : body) {
        auto* fd = nodeAs<ast::FunctionDecl*>(s.get());
        if (!fd || !vars.count(fd->name)) {
            rest.push_back(std::move(s));
            continue;
        }
        auto fn = node<ast::FunctionExpr>(fd->span);
        fn->params = std::move(fd->params);
        fn->returnType = std::move(fd->returnType);
        fn->body = std::move(fd->body);
        fn->strict = fd->strict;
        fn->isGenerator = fd->isGenerator;
        fn->isAsync = fd->isAsync;
        first.push_back(declare(fd->name, std::move(fn), /*isVar=*/true, Span{0, 0, fd->span.file}));
    }
    for (auto& s : rest) first.push_back(std::move(s));
    body = std::move(first);
}

// The names of a scope, each once.
struct Names {
    std::vector<DebugName> list;
    std::unordered_set<std::string> seen;

    void add(const std::string& name, bool constant) {
        if (isUserName(name) && seen.insert(name).second) list.push_back({name, constant});
    }
    void add(const std::string& name, const ast::BindingPattern* pattern, bool constant) {
        if (!pattern) return add(name, constant);
        for (const std::string& n : ast::patternBoundNames(*pattern)) add(n, constant);
    }
    // What a statement list declares for itself. A function is one lowering
    // compiles as a constant, and a class is as good as one.
    void addDeclared(const Statements& stmts) {
        for (const auto& s : stmts) {
            if (const auto* d = ast::exactAs<const ast::VarDecl*>(s.get())) {
                if (!d->isVar) add(d->name, d->pattern.get(), d->isConst || d->isUsing || d->isAwaitUsing);
            } else if (const auto* f = ast::exactAs<const ast::FunctionDecl*>(s.get())) {
                add(f->name, true);
            } else if (const auto* c = ast::exactAs<const ast::ClassDecl*>(s.get())) {
                add(c->name, true);
            }
        }
    }
};

class Instrumenter : public ast::Mutator {
public:
    Instrumenter(const SourceBuffer& source, const InstrumentOptions& options, DebugScript& script)
        : options_(options), script_(script), lines_(source.text()),
          textEnd_(static_cast<uint32_t>(source.text().size())), file_(source.fileId()) {}

    void topLevel(ast::Module& m) {
        const Span start{0, 0, file_};
        fn_ = Function{};
        fn_.top = true;
        fn_.strict = m.strict;
        fn_.index = addFunction("", start, false, false);

        Names names;
        std::unordered_set<std::string> used;
        for (const auto& s : m.body) {
            const auto* imp = ast::exactAs<const ast::ImportDecl*>(s.get());
            if (!imp) continue;
            if (used.empty()) used = ast::getReferencedNames(m.body);
            // One nothing reads may be a type, which has no binding.
            for (const auto& spec : imp->specifiers) {
                if (used.count(spec.local)) names.add(spec.local, true);
            }
        }
        auto first = numberLit(0, start);
        ast::NumberLit* enter = first.get();
        literals_.push_back(enter);
        const std::string frame = frameVar();
        block(m.body, DebugScope::Kind::Module, std::move(names), std::nullopt, Span{textEnd_, textEnd_, file_});
        enter->value = finishFunction(start);
        m.body.insert(m.body.begin(),
                      declare(frame, helper("enter", start, std::move(first), numberLit(0, start)),
                              options_.isModule, start));
        m.body.push_back(discard(helper("leave", start, ident(frame, start)), start));
    }

    // The function a CommonJS wrapper calls with the file's text as its body.
    void commonJs(ast::Module& m) {
        for (auto& s : m.body) {
            auto* fd = nodeAs<ast::FunctionDecl*>(s.get());
            if (!fd || fd->name != "*require*") continue;
            for (auto& inner : fd->body) {
                auto* attempt = nodeAs<ast::TryStmt*>(inner.get());
                if (!attempt || attempt->body.empty()) continue;
                auto* run = nodeAs<ast::ExprStmt*>(attempt->body.front().get());
                auto* call = run ? nodeAs<ast::Call*>(run->expr.get()) : nullptr;
                auto* method = call ? nodeAs<ast::MemberAccess*>(call->callee.get()) : nullptr;
                auto* fn = method ? nodeAs<ast::FunctionExpr*>(method->object.get()) : nullptr;
                if (!fn) continue;
                fn->span = Span{0, textEnd_ + 1, file_};
                named(*fn, "");
                return;
            }
        }
    }

    // Numbers every site from `base`; 0 leaves them all at the number no
    // breakpoint is ever set on.
    void rebase(uint32_t base) {
        for (ast::NumberLit* literal : literals_) literal->value = base == 0 ? 0 : literal->value + base;
    }

    void expr(ast::ExprPtr& e) override {
        const std::string hint = std::exchange(hint_, std::string());
        if (!e) return;
        if (auto* fn = nodeAs<ast::FunctionExpr*>(e.get())) {
            named(*fn, hint);
        } else if (auto* yield = nodeAs<ast::YieldExpr*>(e.get())) {
            const Span span = yield->span;
            expr(yield->argument);
            yield->argument = helper("suspend", span, ident(frameVar(), span), std::move(yield->argument));
            e = helper("resume", span, ident(frameVar(), span), std::move(e));
        } else if (auto* object = nodeAs<ast::ObjectLit*>(e.get())) {
            for (ast::ObjectProp& prop : object->props) {
                expr(prop.keyExpr);
                hint_ = prop.key;
                expr(prop.value);
            }
        } else if (auto* assign = nodeAs<ast::Binary*>(e.get()); assign && assign->op == ast::BinaryOp::Assign) {
            expr(assign->lhs);
            if (const auto* id = ast::exactAs<const ast::Ident*>(assign->lhs.get())) hint_ = id->name;
            if (const auto* m = ast::exactAs<const ast::MemberAccess*>(assign->lhs.get())) hint_ = m->property;
            expr(assign->rhs);
        } else {
            children(*e);
        }
    }

    void function(ast::FunctionExpr& fn) override { named(fn, ""); }

    void function(ast::FunctionDecl& fn) override {
        instrument(fn.name, fn.params, fn.body, fn.span, fn.isAsync, fn.isGenerator, fn.strict, "");
    }

private:
    struct Function {
        uint32_t index = 0;
        uint32_t firstSite = UINT32_MAX;
        bool top = false;
        bool strict = false;
    };
    // `var` is the constant holding the scope's closure; empty outside every
    // scope.
    struct Scope {
        uint32_t index = DebugScope::kNoParent;
        std::string var;
    };

    std::string frameVar() const { return "%f" + std::to_string(fn_.index); }

    uint32_t addFunction(const std::string& name, Span span, bool async, bool generator) {
        const SourceBuffer::LineCol at = lines_.lineCol(span.begin);
        DebugFunction f;
        f.name = name;
        f.line = at.line;
        f.column = at.column;
        const SourceBuffer::LineCol end = lines_.lineCol(span.end);
        f.endLine = end.line;
        f.endColumn = end.column;
        f.async = async;
        f.generator = generator;
        script_.functions.push_back(std::move(f));
        return static_cast<uint32_t>(script_.functions.size() - 1);
    }

    uint32_t finishFunction(Span span) {
        if (fn_.firstSite == UINT32_MAX) addSite(span, DebugSiteKind::End);
        script_.functions[fn_.index].firstSite = fn_.firstSite;
        return fn_.firstSite;
    }

    DebugSite& addSite(Span span, DebugSiteKind kind) {
        const SourceBuffer::LineCol at = lines_.lineCol(span.begin);
        DebugSite site;
        site.line = at.line;
        site.column = at.column;
        site.kind = kind;
        site.function = fn_.index;
        site.scope = scope_.index == DebugScope::kNoParent ? 0 : scope_.index;
        site.caught = caught_;
        if (fn_.firstSite == UINT32_MAX) fn_.firstSite = static_cast<uint32_t>(script_.sites.size());
        script_.sites.push_back(std::move(site));
        return script_.sites.back();
    }

    // The call that checks the site just added, against `scope`.
    ast::ExprPtr checkLast(ast::ExprPtr scope, Span span) {
        auto site = numberLit(static_cast<double>(script_.sites.size() - 1), span);
        literals_.push_back(site.get());
        return helper("at", span, ident(frameVar(), span), std::move(site), std::move(scope));
    }

    // A call made for its effect. At a file's top level it is a declaration,
    // which gives a script no completion value.
    ast::StmtPtr discard(ast::ExprPtr e, Span span) {
        if (!fn_.top) return exprStmt(std::move(e), span);
        return declare("%c" + std::to_string(discarded_++), std::move(e), /*isVar=*/false, span);
    }

    bool isKnown(const std::string& name) const {
        for (uint32_t i = scope_.index; i != DebugScope::kNoParent; i = script_.scopes[i].parent) {
            for (const DebugName& n : script_.scopes[i].names) {
                if (n.name == name) return true;
            }
        }
        return false;
    }

    void paths(const ast::Expr* e, DebugSite& site) const {
        collectPaths(e, [this](const std::string& n) { return isKnown(n); }, site.reads, site.writes);
    }

    // The check before a statement: `reads` are the expressions the statement
    // evaluates itself.
    void before(Span span, Statements& out, std::initializer_list<const ast::Expr*> reads,
                DebugSiteKind kind = DebugSiteKind::Statement, const Names* writes = nullptr) {
        DebugSite& site = addSite(span, kind);
        for (const ast::Expr* e : reads) paths(e, site);
        if (writes) {
            for (const DebugName& n : writes->list) addPath(site.writes, n.name);
        }
        out.push_back(discard(checkLast(ident(scope_.var, span), span), span));
    }

    uint32_t addScope(DebugScope::Kind kind, std::vector<DebugName> names) {
        DebugScope scope;
        scope.kind = kind;
        scope.parent = scope_.index;
        scope.names = std::move(names);
        script_.scopes.push_back(std::move(scope));
        return static_cast<uint32_t>(script_.scopes.size() - 1);
    }

    // `(%i, %w, %v) => { switch (%i) { case 0: if (%w) x = %v; return x; … } }`
    // `object` is the constant of a With's.
    ast::ExprPtr closure(uint32_t index, const std::string& parentVar, Span span,
                         const std::string& object = std::string()) {
        auto choose = node<ast::SwitchStmt>(span);
        choose->discriminant = ident("%i", span);
        const auto addCase = [&](int value) -> Statements& {
            ast::SwitchCase clause;
            clause.test = numberLit(value, span);
            clause.span = span;
            choose->cases.push_back(std::move(clause));
            return choose->cases.back().body;
        };
        addCase(kDebugScopeThis).push_back(returned(node<ast::ThisExpr>(span), span));
        if (!parentVar.empty()) addCase(kDebugScopeParent).push_back(returned(ident(parentVar, span), span));
        if (!object.empty()) addCase(kDebugScopeObject).push_back(returned(ident(object, span), span));
        const std::vector<DebugName>& names = script_.scopes[index].names;
        for (size_t i = 0; i < names.size(); ++i) {
            Statements& body = addCase(static_cast<int>(i));
            if (!names[i].constant) {
                auto write = node<ast::IfStmt>(span);
                write->condition = ident("%w", span);
                write->thenBody.push_back(exprStmt(
                    binary(ast::BinaryOp::Assign, ident(names[i].name, span), ident("%v", span), span), span));
                body.push_back(std::move(write));
            }
            body.push_back(returned(ident(names[i].name, span), span));
        }
        auto fn = node<ast::FunctionExpr>(span);
        fn->isArrow = true;
        fn->kind = ast::FunctionKind::Arrow;
        fn->strict = fn_.strict;
        for (const char* p : {"%i", "%w", "%v"}) fn->params.push_back(parameter(p, span));
        fn->body.push_back(std::move(choose));
        return fn;
    }

    // Opens a scope over `names`: the constant with its closure goes to `out`,
    // and everything until `scope_` is put back is in it.
    void open(DebugScope::Kind kind, std::vector<DebugName> names, Span span, Statements& out,
              const std::string& object = std::string()) {
        const std::string parent = scope_.var;
        const uint32_t index = addScope(kind, std::move(names));
        const std::string var = "%s" + std::to_string(index);
        const bool isVar = kind == DebugScope::Kind::Module && options_.isModule;
        out.push_back(declare(var, closure(index, parent, span, object), isVar, span));
        scope_ = {index, var};
    }

    // A statement list in a scope of its own when it declares anything or
    // `names` holds any: a loop's or a catch's binding, a parameter.
    // `head` puts a check first, `end` one after the last statement.
    void block(Statements& stmts, DebugScope::Kind kind, Names names, std::optional<Span> head = std::nullopt,
               std::optional<Span> end = std::nullopt) {
        Names own;
        own.addDeclared(stmts);
        const bool whole = kind == DebugScope::Kind::Function || kind == DebugScope::Kind::Module;
        if (whole) {
            for (const std::string& n : ast::getHoistedVarDeclarations(stmts)) own.add(n, false);
        }
        for (const DebugName& n : names.list) own.add(n.name, n.constant);

        const bool ends = !stmts.empty() && isJump(stmts.back().get());
        const Scope outer = scope_;
        Span at{0, 0, file_};
        for (const auto& s : stmts) {
            if (!isReal(s->span)) continue;
            at.begin = s->span.begin;
            at.end = s->span.end;
            break;
        }
        Statements out;
        out.reserve(stmts.size() * 2 + 2);
        if (whole || !own.list.empty()) open(kind, std::move(own.list), at, out);
        if (head) before(*head, out, {}, DebugSiteKind::LoopHead);
        for (auto& s : stmts) {
            statement(std::move(s), out, true);
            const std::string* object = out.empty() ? nullptr : with_scope::objectBinding(out.back().get());
            if (object) {
                const std::string name = *object;
                open(DebugScope::Kind::With, {}, out.back()->span, out, name);
            }
        }
        if (end && !ends) before(*end, out, {}, DebugSiteKind::End);
        scope_ = outer;
        stmts = std::move(out);
    }

    void named(ast::FunctionExpr& fn, const std::string& hint) {
        // The constructor a class did not write is `constructor(...args) {
        // super(...args); }` at the class's own place.
        if (fn.kind == ast::FunctionKind::ClassConstructor &&
            (fn.body.empty() || (fn.body.size() == 1 && fn.body[0]->span.begin == fn.span.begin))) {
            return;
        }
        const bool plain = fn.kind == ast::FunctionKind::Normal || fn.kind == ast::FunctionKind::Arrow;
        const std::string& name = (plain && !fn.name.empty()) || hint.empty() ? fn.name : hint;
        instrument(name, fn.params, fn.body, fn.span, fn.isAsync, fn.isGenerator, fn.strict,
                   fn.kind == ast::FunctionKind::Normal ? fn.name : std::string());
    }

    void instrument(const std::string& name, std::vector<ast::Param>& parameters, Statements& body, Span span,
                    bool async, bool generator, bool strict, const std::string& ownName) {
        params(parameters);  // the defaults run before the function's scope is there
        const Function outerFn = fn_;
        const Scope outerScope = scope_;
        const bool outerCaught = std::exchange(caught_, false);
        const bool outerAwait = std::exchange(inForAwait_, false);
        fn_ = Function{};
        fn_.strict = strict;
        fn_.index = addFunction(name, span, async, generator);
        const std::string frame = frameVar();

        Statements out;
        size_t directives = 0;
        while (directives < body.size() && isDirective(body[directives].get())) ++directives;
        for (size_t i = 0; i < directives; ++i) out.push_back(std::move(body[i]));
        body.erase(body.begin(), body.begin() + static_cast<std::ptrdiff_t>(directives));
        joinFunctionsToVars(body);

        Names names;
        for (const ast::Param& p : parameters) names.add(p.name, p.pattern.get(), false);
        names.add(ownName, true);

        auto first = numberLit(0, span);
        ast::NumberLit* enter = first.get();
        literals_.push_back(enter);
        const Span close{span.end > span.begin ? span.end - 1 : span.begin, span.end, span.file};
        block(body, DebugScope::Kind::Function, std::move(names), std::nullopt, close);
        enter->value = finishFunction(span);

        out.push_back(declare(frame,
                              helper("enter", span, std::move(first), numberLit(async || generator ? 1 : 0, span)),
                              /*isVar=*/false, span));
        auto guard = node<ast::TryStmt>(span);
        guard->body = std::move(body);
        guard->hasCatch = true;
        guard->hasCatchParam = true;
        guard->catchName = "%e" + std::to_string(fn_.index);
        auto raise = node<ast::ThrowStmt>(span);
        raise->value = helper("threw", span, ident(frame, span), ident(guard->catchName, span));
        guard->catchBody.push_back(std::move(raise));
        guard->hasFinally = true;
        guard->finallyBody.push_back(exprStmt(helper("leave", span, ident(frame, span)), span));
        out.push_back(std::move(guard));
        body = std::move(out);

        fn_ = outerFn;
        scope_ = outerScope;
        caught_ = outerCaught;
        inForAwait_ = outerAwait;
    }

    bool isScriptMarker(const ast::ExprStmt& s) const {
        if (options_.classicScriptMarker.empty()) return false;
        const auto* b = ast::exactAs<const ast::Binary*>(s.expr.get());
        const auto* m = b ? ast::exactAs<const ast::MemberAccess*>(b->lhs.get()) : nullptr;
        return m && m->property == options_.classicScriptMarker;
    }

    // One statement, its check before it. `checked` is false for the statement
    // of a label, whose own check stands before the label.
    void statement(ast::StmtPtr s, Statements& out, bool checked) {
        const Span span = s->span;
        const bool stops = checked && isReal(span);
        if (auto* fd = nodeAs<ast::FunctionDecl*>(s.get())) {
            function(*fd);
        } else if (auto* decl = nodeAs<ast::VarDecl*>(s.get())) {
            variable(*decl, stops, out);
        } else if (auto* e = nodeAs<ast::ExprStmt*>(s.get())) {
            if (!isDirective(e) && !isScriptMarker(*e)) {
                if (stops) before(span, out, {e->expr.get()});
                expr(e->expr);
            }
        } else if (auto* ret = nodeAs<ast::ReturnStmt*>(s.get())) {
            if (stops) before(span, out, {ret->value.get()});
            expr(ret->value);
        } else if (auto* raise = nodeAs<ast::ThrowStmt*>(s.get())) {
            if (stops) before(span, out, {raise->value.get()});
            expr(raise->value);
        } else if (auto* branch = nodeAs<ast::IfStmt*>(s.get())) {
            if (stops) before(span, out, {branch->condition.get()});
            expr(branch->condition);
            block(branch->thenBody, DebugScope::Kind::Block, {});
            block(branch->elseBody, DebugScope::Kind::Block, {});
        } else if (auto* inner = nodeAs<ast::BlockStmt*>(s.get())) {
            block(inner->stmts, DebugScope::Kind::Block, {});
        } else if (nodeAs<ast::BreakStmt*>(s.get())) {
            if (stops) before(span, out, {});
        } else if (nodeAs<ast::ContinueStmt*>(s.get())) {
            if (stops) before(span, out, {});
            if (inForAwait_) out.push_back(discard(helper("suspend", span, ident(frameVar(), span)), span));
        } else if (nodeAs<ast::DebuggerStmt*>(s.get())) {
            if (isReal(span)) before(span, out, {}, DebugSiteKind::Debugger);
        } else if (auto* cls = nodeAs<ast::ClassDecl*>(s.get())) {
            if (stops) before(span, out, {});
            children(*cls);
        } else if (auto* choose = nodeAs<ast::SwitchStmt*>(s.get())) {
            if (stops) before(span, out, {choose->discriminant.get()});
            switchStmt(*choose);
        } else if (auto* attempt = nodeAs<ast::TryStmt*>(s.get())) {
            tryStmt(*attempt);
        } else if (auto* labeled = nodeAs<ast::LabeledStmt*>(s.get())) {
            label(*labeled, stops, out);
        } else {
            loop(*s, stops, out);
        }
        out.push_back(std::move(s));
    }

    void variable(ast::VarDecl& decl, bool stops, Statements& out) {
        if (stops && decl.init) {
            Names written;
            written.add(decl.name, decl.pattern.get(), false);
            before(decl.span, out, {decl.init.get()}, DebugSiteKind::Statement, &written);
        }
        hint_ = decl.name;
        expr(decl.init);
        if (decl.pattern) pattern(*decl.pattern);
    }

    void label(ast::LabeledStmt& labeled, bool stops, Statements& out) {
        const ast::Stmt* body = labeled.body.get();
        const bool loopChecks =
            ast::exactAs<const ast::WhileStmt*>(body) || ast::exactAs<const ast::DoWhileStmt*>(body);
        if (stops && !loopChecks) before(labeled.span, out, {});
        Statements inner;
        const Span span = body->span;
        statement(std::move(labeled.body), inner, false);
        if (inner.size() == 1) {
            labeled.body = std::move(inner.front());
            return;
        }
        auto all = node<ast::BlockStmt>(span);
        all->stmts = std::move(inner);
        labeled.body = std::move(all);
    }

    void switchStmt(ast::SwitchStmt& choose) {
        expr(choose.discriminant);
        Names names;
        for (const ast::SwitchCase& clause : choose.cases) names.addDeclared(clause.body);
        const Scope outer = scope_;
        const bool scoped = !names.list.empty();
        const uint32_t index = scoped ? addScope(DebugScope::Kind::Block, std::move(names.list)) : 0;
        for (size_t i = 0; i < choose.cases.size(); ++i) {
            ast::SwitchCase& clause = choose.cases[i];
            scope_ = outer;
            expr(clause.test);
            if (clause.body.empty()) continue;
            Statements out;
            if (scoped) {
                // Every clause can be the first to run, so each has the
                // scope's closure for itself.
                const std::string var = "%s" + std::to_string(index) + "_" + std::to_string(i);
                out.push_back(declare(var, closure(index, outer.var, clause.span), false, clause.span));
                scope_ = {index, var};
            }
            for (auto& s : clause.body) statement(std::move(s), out, true);
            clause.body = std::move(out);
        }
        scope_ = outer;
    }

    void tryStmt(ast::TryStmt& attempt) {
        const bool outerCaught = caught_;
        caught_ = caught_ || attempt.hasCatch;
        block(attempt.body, DebugScope::Kind::Block, {});
        caught_ = outerCaught;
        if (attempt.hasCatch) {
            const Span span = attempt.span;
            if (!attempt.hasCatchParam || attempt.catchPattern) {
                attempt.catchName = "%t" + std::to_string(catches_++);
                attempt.hasCatchParam = true;
            }
            if (attempt.catchPattern) {
                auto bind = node<ast::VarDecl>(Span{0, 0, file_});
                bind->pattern = std::move(attempt.catchPattern);
                bind->init = ident(attempt.catchName, span);
                attempt.catchBody.insert(attempt.catchBody.begin(), std::move(bind));
            }
            Names names;
            names.add(attempt.catchName, false);
            block(attempt.catchBody, DebugScope::Kind::Catch, std::move(names));
            attempt.catchBody.insert(
                attempt.catchBody.begin(),
                discard(helper("caught", span, ident(frameVar(), span), ident(attempt.catchName, span)), span));
        }
        if (attempt.hasFinally) block(attempt.finallyBody, DebugScope::Kind::Block, {});
    }

    // `e`, checked first at a loop-head site.
    void checkedHead(ast::ExprPtr& e, ast::ExprPtr scope) {
        const Span span = e->span;
        ast::ExprPtr check = checkLast(std::move(scope), span);
        expr(e);
        e = binary(ast::BinaryOp::Comma, std::move(check), std::move(e), span);
    }

    void loop(ast::Stmt& s, bool stops, Statements& out) {
        const bool outerAwait = std::exchange(inForAwait_, false);
        if (auto* w = nodeAs<ast::WhileStmt*>(&s)) {
            paths(w->condition.get(), addSite(w->condition->span, DebugSiteKind::LoopHead));
            checkedHead(w->condition, ident(scope_.var, w->span));
            block(w->body, DebugScope::Kind::Block, {});
        } else if (auto* d = nodeAs<ast::DoWhileStmt*>(&s)) {
            block(d->body, DebugScope::Kind::Block, {});
            paths(d->condition.get(), addSite(d->condition->span, DebugSiteKind::LoopHead));
            checkedHead(d->condition, ident(scope_.var, d->span));
        } else if (auto* f = nodeAs<ast::ForStmt*>(&s)) {
            forStmt(*f, stops, out);
        } else if (auto* in = nodeAs<ast::ForInStmt*>(&s)) {
            if (stops) before(in->span, out, {in->object.get()});
            expr(in->object);
            if (in->pattern) pattern(*in->pattern);
            Names names;
            if (in->isConst || in->isLet) names.add(in->name, in->pattern.get(), in->isConst);
            block(in->body, DebugScope::Kind::Block, std::move(names));
        } else if (auto* of = nodeAs<ast::ForOfStmt*>(&s)) {
            if (stops) before(of->span, out, {of->iterable.get()});
            expr(of->iterable);
            if (of->pattern) pattern(*of->pattern);
            Names names;
            const bool fixed = of->isConst || of->isUsing || of->isAwaitUsing;
            if (fixed || of->isLet) names.add(of->name, of->pattern.get(), fixed);
            inForAwait_ = of->isAwait;
            block(of->body, DebugScope::Kind::Block, std::move(names));
            if (of->isAwait) {
                // The loop awaits where no `await` is written: before each
                // turn, the first included.
                const Span span = of->span;
                of->iterable = helper("suspend", span, ident(frameVar(), span), std::move(of->iterable));
                of->body.push_back(discard(helper("suspend", span, ident(frameVar(), span)), span));
            }
        }
        inForAwait_ = outerAwait;
    }

    void forStmt(ast::ForStmt& f, bool stops, Statements& out) {
        Names names;
        names.addDeclared(f.init);
        if (stops) {
            DebugSite& site = addSite(f.span, DebugSiteKind::Statement);
            for (const auto& s : f.init) {
                if (const auto* d = ast::exactAs<const ast::VarDecl*>(s.get())) paths(d->init.get(), site);
                if (const auto* e = ast::exactAs<const ast::ExprStmt*>(s.get())) paths(e->expr.get(), site);
            }
            out.push_back(discard(checkLast(ident(scope_.var, f.span), f.span), f.span));
        }
        for (auto& s : f.init) children(*s);

        // One stop a turn, at the update or, without one, at the test. A
        // closure made there is over that turn's copy of the loop's names.
        ast::ExprPtr& head = f.update ? f.update : f.condition;
        std::optional<Span> bodyHead;
        if (head) {
            const Scope outer = scope_;
            ast::ExprPtr scope;
            if (names.list.empty()) {
                scope = ident(outer.var, head->span);
            } else {
                const uint32_t index = addScope(DebugScope::Kind::Block, names.list);
                scope = closure(index, outer.var, head->span);
                scope_.index = index;
            }
            paths(head.get(), addSite(head->span, DebugSiteKind::LoopHead));
            scope_ = outer;
            checkedHead(head, std::move(scope));
        } else {
            bodyHead = f.span;
        }
        if (f.update) expr(f.condition);
        block(f.body, DebugScope::Kind::Block, std::move(names), bodyHead);
    }

    const InstrumentOptions& options_;
    DebugScript& script_;
    LineTable lines_;
    uint32_t textEnd_;
    uint16_t file_;
    Function fn_;
    Scope scope_;
    bool caught_ = false;
    bool inForAwait_ = false;
    std::string hint_;  // what a function met next would be called
    uint32_t discarded_ = 0;
    uint32_t catches_ = 0;
    std::vector<ast::NumberLit*> literals_;  // each a site's index until `rebase`
};

}  // namespace

void instrumentForDebugging(ast::Module& module, const SourceBuffer& source, const std::string& file,
                            const InstrumentOptions& options, const DebugScriptSink& sink) {
    DebugScript script;
    script.file = file;
    script.text = std::string(source.text());
    Instrumenter pass(source, options, script);
    if (options.commonJs) pass.commonJs(module);
    else pass.topLevel(module);
    if (script.sites.empty()) return;
    pass.rebase(sink(std::move(script)));
}

}  // namespace bronze::modules
