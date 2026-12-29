#include "parse/eval_code.h"

#include <algorithm>
#include <memory>

#include "ast/mutate.h"
#include "parse/scope_nodes.h"
#include "parse/with_scope.h"

namespace bronze::with_scope {

namespace {

using ast::nodeAs;

class EvalFinder final : public ast::Mutator {
public:
    bool found = false;

    void expr(ExprPtr& e) override {
        if (!e || found) return;
        if (const auto* c = nodeAs<ast::Call*>(e.get()); c && namesEval(*c)) found = true;
        else children(*e);
    }
    void function(ast::FunctionExpr&) override {}
    void function(ast::FunctionDecl&) override {}
};

class CallerThis final : public ast::Mutator {
public:
    CallerThis(bool direct, bool hasNewTarget, DiagnosticSink& diags)
        : direct_(direct), hasNewTarget_(hasNewTarget), diags_(diags) {}

    void expr(ExprPtr& e) override {
        if (!e) return;
        const Span span = e->span;
        if (nodeAs<ast::ThisExpr*>(e.get())) {
            e = direct_ ? call(ident(kAccess, span), span, number(kThisIndex, span)) : ident("globalThis", span);
        } else if (nodeAs<ast::NewTargetExpr*>(e.get())) {
            if (!hasNewTarget_) return diags_.error(span, "new.target expression is not allowed here");
            e = call(ident(kAccess, span), span, number(kNewTargetIndex, span));
        } else if (auto* cls = nodeAs<ast::ClassExpr*>(e.get())) {
            classBody(cls->superClass, cls->methods);
        } else {
            children(*e);
        }
    }
    void stmt(StmtPtr& s) override {
        if (!s) return;
        if (auto* cls = nodeAs<ast::ClassDecl*>(s.get())) classBody(cls->superClass, cls->methods);
        else children(*s);
    }
    void function(ast::FunctionExpr& fn) override {
        if (fn.isArrow) Mutator::function(fn);
    }
    void function(ast::FunctionDecl&) override {}

private:
    void classBody(ExprPtr& superClass, std::vector<ast::ClassMethod>& methods) {
        expr(superClass);
        for (ast::ClassMethod& m : methods) expr(m.keyExpr);
    }

    bool direct_;
    bool hasNewTarget_;
    DiagnosticSink& diags_;
};

ExprPtr accessing(size_t index, ExprPtr mode, ExprPtr value, ExprPtr holder, Span span) {
    return call(ident(kAccess, span), span, number(index, span), std::move(mode), std::move(value), std::move(holder));
}

ExprPtr undefined(Span span) { return node<ast::UndefinedLit>(span); }

std::unique_ptr<ast::FunctionExpr> function(ast::FunctionKind kind, std::vector<const char*> params, StmtPtr body,
                                            Span span) {
    auto fn = node<ast::FunctionExpr>(span);
    fn->kind = kind;
    fn->isArrow = kind == ast::FunctionKind::Arrow;
    fn->strict = true;
    for (const char* name : params) {
        ast::Param p;
        p.name = name;
        p.span = span;
        fn->params.push_back(std::move(p));
    }
    fn->body.push_back(std::move(body));
    return fn;
}

void accessor(ast::ObjectLit& object, const char* name, ast::AccessorKind kind,
              std::unique_ptr<ast::FunctionExpr> fn) {
    ast::ObjectProp prop;
    prop.key = name;
    prop.accessor = kind;
    prop.value = std::move(fn);
    object.props.push_back(std::move(prop));
}

constexpr const char* kSelf = "eval.self";
constexpr const char* kOptional = "eval.optional";

// `{ get value() { return access(i, false, undefined, holder); }, set value(v) { ... },
//    get call() { <the value, to be called on `self`> } }`
std::unique_ptr<ast::ObjectLit> reference(const ExprPtr& index, const char* self, bool isSuper, Span span) {
    const auto at = [&]() -> ExprPtr {
        if (const auto* n = nodeAs<ast::NumberLit*>(index.get())) return number(static_cast<size_t>(n->value), span);
        return ident(kIndex, span);
    };
    // The key of a `super[key]` becomes a property key when it is first used,
    // and once.
    const auto holder = [&]() -> ExprPtr {
        if (!isSuper) return ident(kHolder, span);
        return binary(ast::BinaryOp::Assign, ident(kHolder, span),
                      call(ident("__bronze_eval_key", span), span, ident(kHolder, span)), span);
    };
    const auto read = [&] {
        return call(ident(kAccess, span), span, at(), boolean(false, span), undefined(span), holder());
    };
    auto object = bareObject(span);
    using Kind = ast::FunctionKind;
    accessor(*object, "value", ast::AccessorKind::Getter, function(Kind::Accessor, {}, returning(read(), span), span));
    accessor(*object, "value", ast::AccessorKind::Setter,
             function(Kind::Accessor, {kValue},
                      statement(call(ident(kAccess, span), span, at(), boolean(true, span), ident(kValue, span),
                                     holder()),
                                span),
                      span));
    accessor(*object, "call", ast::AccessorKind::Getter,
             function(Kind::Accessor, {},
                      returning(call(ident("__bronze_with_bind", span), span, ident(self, span), read()), span), span));
    if (isSuper) {
        auto error = node<ast::NewExpr>(span);
        error->callee = ident("ReferenceError", span);
        error->args.push_back(text("Unsupported reference to 'super'", span));
        auto thrown = node<ast::ThrowStmt>(span);
        thrown->value = std::move(error);
        accessor(*object, "delete", ast::AccessorKind::Getter, function(Kind::Accessor, {}, std::move(thrown), span));
    }
    return object;
}

std::string joined(const std::vector<std::string>& names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : ",") + n;
    return out;
}

}  // namespace

size_t Caller::firstName() const { return kFirstPrivate + privateNames.size(); }

size_t Caller::numberOf(const std::string& privateName) const {
    const auto at = std::find(privateNames.begin(), privateNames.end(), privateName);
    return at == privateNames.end() ? 0 : kFirstPrivate + static_cast<size_t>(at - privateNames.begin());
}

// `snpca#x,#y;`: a letter for each thing allowed, then the private names.
Caller readCaller(const std::string& evalCode) {
    Caller c;
    const size_t end = evalCode.find(';');
    if (end == std::string::npos) return c;
    c.direct = true;
    c.end = end + 1;
    const size_t names = std::min(evalCode.find('#'), end);
    const std::string letters = evalCode.substr(0, names);
    const auto has = [&](char letter) { return letters.find(letter) != std::string::npos; };
    c.strict = has('s');
    c.hasNewTarget = has('n');
    c.superMember = has('p');
    c.superCall = has('c');
    c.argumentsBarred = has('a');
    for (size_t at = names; at < end;) {
        const size_t comma = std::min(evalCode.find(',', at), end);
        c.privateNames.push_back(evalCode.substr(at, comma - at));
        at = comma + 1;
    }
    return c;
}

std::string writeCaller(const ast::EvalSite& site, bool strict, bool hasNewTarget) {
    std::string out;
    if (strict) out += 's';
    if (hasNewTarget) out += 'n';
    if (site.superMember) out += 'p';
    if (site.superCall) out += 'c';
    if (site.argumentsBarred) out += 'a';
    std::vector<std::string> names;
    for (const auto& [name, number] : site.privateNames) names.push_back(name);
    return out + joined(names) + ";";
}

Answers siteAnswers(const ast::EvalSite& site, Span span) {
    Answers out;
    const auto answer = [&](size_t index, ExprPtr value) {
        std::vector<StmtPtr> body;
        body.push_back(returning(std::move(value), span));
        out.emplace_back(index, std::move(body));
    };
    const auto handOn = [&](size_t index) {
        return accessing(index, ident(kWrite, span), ident(kValue, span), ident(kHolder, span), span);
    };
    const auto readOrWrite = [&](const auto& reference) {
        ExprPtr stored = binary(ast::BinaryOp::Assign, reference(), ident(kValue, span), span);
        return choose(ident(kWrite, span), std::move(stored), reference(), span);
    };
    if (site.superMember) {
        answer(kSuperIndex, site.callersSuper ? handOn(kSuperIndex) : readOrWrite([&]() -> ExprPtr {
            auto m = node<ast::SuperMember>(span);
            m->homeBinding = site.superHome;
            m->propertyExpr = ident(kHolder, span);
            m->fromStatic = site.superFromStatic;
            m->fromObjectLiteral = site.superFromObjectLiteral;
            return m;
        }));
    }
    if (site.superCall) {
        if (site.superCallHome.empty()) {
            answer(kSuperCallIndex, handOn(kSuperCallIndex));
        } else {
            auto c = node<ast::SuperCall>(span);
            c->homeBinding = site.superCallHome;
            auto spread = node<ast::SpreadElement>(span);
            spread->argument = ident(kValue, span);
            c->args.push_back(std::move(spread));
            answer(kSuperCallIndex, std::move(c));
        }
    }
    size_t index = kFirstPrivate;
    for (const auto& [name, callers] : site.privateNames) {
        if (callers) {
            answer(index++, handOn(callers));
            continue;
        }
        auto isIn = binary(ast::BinaryOp::In, ident(name, span), ident(kHolder, span), span);
        auto asked = binary(ast::BinaryOp::StrictEq, ident(kWrite, span), text("in", span), span);
        answer(index++, choose(std::move(asked), std::move(isIn), readOrWrite([&]() -> ExprPtr {
            auto m = node<ast::MemberAccess>(span);
            m->object = ident(kHolder, span);
            m->property = name;
            m->isPrivate = true;
            return m;
        }), span));
    }
    return out;
}

ExprPtr callersPrivate(size_t index, ExprPtr object, bool optional, Span span) {
    ExprPtr made = call(ident(kPrivate, span), span, number(index, span), std::move(object), boolean(optional, span));
    ExprPtr m = member(std::move(made), "value", span);
    static_cast<ast::MemberAccess&>(*m).optional = optional;
    return m;
}

ExprPtr callersSuper(ExprPtr key, Span span) {
    return member(call(ident(kSuper, span), span, ExprPtr(node<ast::ThisExpr>(span)), std::move(key)), "value", span);
}

ExprPtr callersSuperCall(std::vector<ExprPtr> args, Span span) {
    auto list = node<ast::ArrayLit>(span);
    list->elements = std::move(args);
    return call(ident(kAccess, span), span, number(kSuperCallIndex, span), boolean(true, span), ExprPtr(std::move(list)));
}

ExprPtr callersPrivateIn(size_t index, ExprPtr object, Span span) {
    return accessing(index, text("in", span), undefined(span), std::move(object), span);
}

bool isCallersReference(const ast::Expr* e, const char* maker) {
    const auto* m = ast::exactAs<const ast::MemberAccess*>(e);
    const auto* c = m ? ast::exactAs<const ast::Call*>(m->object.get()) : nullptr;
    const auto* made = c ? ast::exactAs<const ast::Ident*>(c->callee.get()) : nullptr;
    return made && made->name == maker;
}

std::vector<StmtPtr> referenceMakers(const Caller& caller, Span span) {
    std::vector<StmtPtr> out;
    if (!caller.privateNames.empty()) {
        // `o?.#x` of a nullish `o` ends its chain.
        ExprPtr none = binary(ast::BinaryOp::LogicalAnd, ident(kOptional, span),
                              binary(ast::BinaryOp::Eq, ident(kHolder, span), node<ast::NullLit>(span), span), span);
        ExprPtr made = choose(std::move(none), undefined(span), reference(ident(kIndex, span), kHolder, false, span), span);
        out.push_back(constant(kPrivate, function(ast::FunctionKind::Arrow, {kIndex, kHolder, kOptional},
                                                  returning(std::move(made), span), span), span));
    }
    if (caller.superMember) {
        out.push_back(constant(kSuper, function(ast::FunctionKind::Arrow, {kSelf, kHolder},
                                                returning(reference(number(kSuperIndex, span), kSelf, true, span), span),
                                                span), span));
    }
    return out;
}

bool callsEval(std::vector<StmtPtr>& body) {
    EvalFinder finder;
    finder.list(body);
    return finder.found;
}

void takeCallersThis(std::vector<StmtPtr>& body, bool direct, bool hasNewTarget, DiagnosticSink& diags) {
    CallerThis(direct, hasNewTarget, diags).list(body);
}

}  // namespace bronze::with_scope
