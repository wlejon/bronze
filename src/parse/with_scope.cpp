#include "parse/with_scope.h"

#include <algorithm>
#include <iterator>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ast/ast.h"
#include "ast/mutate.h"
#include "ast/queries.h"
#include "ast/var_assign.h"
#include "parse/eval_code.h"
#include "parse/rebindable.h"
#include "parse/scope_nodes.h"

namespace bronze::with_scope {

namespace {

using ast::nodeAs;

constexpr const char* kRef = "with.ref";
constexpr const char* kOld = "with.old";

// An object that stands for bindings, which a function called by such a name
// is not handed as `this`.
bool holdsBindings(const std::string& object) {
    return hasPrefix(object, kVarsPrefix) || hasPrefix(object, kFramePrefix);
}

bool isAnonymousFunction(const ast::Expr* e) {
    if (const auto* fn = ast::exactAs<const ast::FunctionExpr*>(e)) return fn->name.empty();
    if (const auto* cls = ast::exactAs<const ast::ClassExpr*>(e)) return cls->name.empty();
    return false;
}

// `value` where it takes `name` when it is a function without one
// (NamedEvaluation), which it does not where it is an argument.
ExprPtr named(const std::string& name, ExprPtr value) {
    if (name == "__proto__" || !isAnonymousFunction(value.get())) return value;
    const Span span = value->span;
    auto object = node<ast::ObjectLit>(span);
    ast::ObjectProp prop;
    prop.key = name;
    prop.value = std::move(value);
    object->props.push_back(std::move(prop));
    return member(std::move(object), name, span);
}

// The compiler's own names are not looked for in an object, and neither is a
// console method, which is one name in this tree.
bool isSourceName(const std::string& name) {
    return !name.empty() && name.find_first_of(".%*#") == std::string::npos && name.rfind("__bronze", 0) != 0;
}

class Resolver final : public ast::Mutator {
public:
    Resolver(ast::Module& module, uint16_t fileId, DiagnosticSink& diags)
        : module_(module), diags_(diags), strict_(module.strict), fileId_(fileId) {
        for (const auto& [marker, strict] : module.scriptStrictness) strictFrom_[marker] = strict;
    }

    void run() {
        Statements& body = module_.body;
        if (module_.evalCode) return evalCode(body, *module_.evalCode);
        if (module_.classicScript) {
            // The names of its top level are found where every script's are.
            const Within scope(*this, {});
            return statements(body);
        }
        Names names = bodyNames(body);
        for (const StmtPtr& s : body) {
            const auto* imported = ast::exactAs<const ast::ImportDecl*>(s.get());
            if (!imported) continue;
            for (const ast::ImportSpecifier& spec : imported->specifiers) names[spec.local] = Declared::Import;
        }
        inVarScope(body, std::move(names));
    }

    void expr(ExprPtr& e) override {
        if (!e) return;
        const Span span = e->span;
        if (const auto* id = nodeAs<ast::Ident*>(e.get())) {
            const std::string name = id->name;
            if (const Objects objects = crossed(name); !objects.empty()) e = read(objects, name, span);
        } else if (auto* unary = nodeAs<ast::Unary*>(e.get()); unary && takesReference(unary->op)) {
            const auto* target = nodeAs<ast::Ident*>(unary->operand.get());
            const Objects objects = target ? crossed(target->name) : Objects{};
            if (unary->op == ast::UnaryOp::Delete && isCallersReference(unary->operand.get(), kSuper)) {
                e = std::move(unary->operand);
                static_cast<ast::MemberAccess&>(*e).property = "delete";
            }
            if (objects.empty()) return children(*e);
            const std::string name = target->name;
            const ast::UnaryOp op = unary->op;
            e = select(objects, 0, name, span, [&](ExprPtr reference) -> ExprPtr {
                // A binding is not deleted, unless eval code made it.
                if (op == ast::UnaryOp::Delete && isOfFrame(reference.get())) return boolean(false, span);
                const bool steps = op == ast::UnaryOp::PreInc || op == ast::UnaryOp::PreDec || op == ast::UnaryOp::PostInc || op == ast::UnaryOp::PostDec;
                if (strict_ && steps && nodeAs<ast::MemberAccess*>(reference.get())) return stepped(std::move(reference), op, name, span);
                auto u = node<ast::Unary>(span);
                u->op = op;
                u->operand = std::move(reference);
                u->parenthesized = true;
                return u;
            });
        } else if (auto* assigned = nodeAs<ast::Binary*>(e.get()); assigned && ast::isAssignOp(assigned->op)) {
            const auto* target = nodeAs<ast::Ident*>(assigned->lhs.get());
            const Objects objects = target ? crossed(target->name) : Objects{};
            if (objects.empty()) return children(*e);
            const std::string name = target->name;
            const ast::BinaryOp op = assigned->op;
            ExprPtr value = std::move(assigned->rhs);
            expr(value);
            e = assign(objects, name, op, std::move(value), span);
        } else if (auto* c = nodeAs<ast::Call*>(e.get())) {
            const bool direct = namesEval(*c) && !isBound("eval");
            if (!direct) callee(c->callee);
            for (ExprPtr& arg : c->args) expr(arg);
            if (direct) e = directEval(std::move(c->args), c->evalSite ? *c->evalSite : ast::EvalSite{}, span);
        } else if (auto* tagged = nodeAs<ast::TaggedTemplate*>(e.get())) {
            callee(tagged->tag);
            if (tagged->templateLit) {
                for (ExprPtr& part : tagged->templateLit->exprs) expr(part);
            }
        } else if (auto* destructure = nodeAs<ast::DestructuringAssign*>(e.get())) {
            expr(destructure->value);
            if (destructure->pattern) targets(*destructure->pattern, true);
        } else if (auto* cls = nodeAs<ast::ClassExpr*>(e.get())) {
            classBody(cls->name, cls->superClass, cls->superName, cls->methods);
        } else {
            children(*e);
        }
    }

    void stmt(StmtPtr& s) override {
        if (!s) return;
        if (auto* decl = nodeAs<ast::VarDecl*>(s.get())) {
            variable(s, *decl);
        } else if (auto* loop = nodeAs<ast::ForStmt*>(s.get())) {
            const Within scope(*this, lexical(ast::getScopeDeclarations(loop->init)));
            for (StmtPtr& init : loop->init) stmt(init);
            expr(loop->condition);
            expr(loop->update);
            list(loop->body);
        } else if (auto* forIn = nodeAs<ast::ForInStmt*>(s.get())) {
            head(*forIn, forIn->object, forIn->isConst || forIn->isLet);
        } else if (auto* forOf = nodeAs<ast::ForOfStmt*>(s.get())) {
            head(*forOf, forOf->iterable,
                 forOf->isConst || forOf->isLet || forOf->isUsing || forOf->isAwaitUsing);
        } else if (auto* sw = nodeAs<ast::SwitchStmt*>(s.get())) {
            expr(sw->discriminant);
            std::vector<std::string> names;
            for (const ast::SwitchCase& clause : sw->cases) {
                for (std::string& n : ast::getScopeDeclarations(clause.body)) names.push_back(std::move(n));
            }
            const Within scope(*this, lexical(names));
            for (ast::SwitchCase& clause : sw->cases) {
                expr(clause.test);
                statements(clause.body);
            }
        } else if (auto* attempt = nodeAs<ast::TryStmt*>(s.get())) {
            list(attempt->body);
            {
                Names names = lexical(ast::getScopeDeclarations(attempt->catchBody));
                std::vector<std::string> caught;
                if (attempt->hasCatchParam) addBound(attempt->catchName, attempt->catchPattern.get(), caught);
                add(names, caught, Declared::Variable);
                const Within scope(*this, std::move(names));
                if (attempt->catchPattern) targets(*attempt->catchPattern, false);
                statements(attempt->catchBody);
            }
            list(attempt->finallyBody);
        } else if (auto* cls = nodeAs<ast::ClassDecl*>(s.get())) {
            classBody(cls->name, cls->superClass, cls->superName, cls->methods);
        } else {
            children(*s);
        }
    }

    void list(Statements& stmts) override {
        const Within scope(*this, lexical(ast::getScopeDeclarations(stmts)));
        statements(stmts);
    }

    void function(ast::FunctionExpr& fn) override {
        const bool bindsName = fn.kind == ast::FunctionKind::Normal && !fn.isArrow;
        functionBody(fn.params, fn.body, bindsName ? fn.name : std::string(), fn.isArrow, fn.strict);
    }

    void function(ast::FunctionDecl& fn) override {
        functionBody(fn.params, fn.body, std::string(), /*isArrow=*/false, fn.strict);
    }

private:
    // The constants of the objects a name is looked for in, innermost first.
    using Objects = std::vector<std::string>;

    enum class Declared : uint8_t { Variable, Lexical, Import };
    using Names = std::unordered_map<std::string, Declared>;

    // One scope: the names it binds, or an object that is asked for them. A
    // frame of eval code is both: an object with these names and no other.
    struct Scope {
        std::string object;
        Names names;
        std::unordered_map<std::string, size_t> index;  // of a frame's name, for `access`
        std::vector<std::string> used;                  // the names of a frame the text mentions
        bool isFrame() const { return hasPrefix(object, kFramePrefix); }
        bool isVars() const { return hasPrefix(object, kVarsPrefix); }
    };

    class Within {
    public:
        Within(Resolver& r, Names names) : r_(r) {
            r_.scopes_.push_back(Scope{std::string(), std::move(names), {}, {}});
        }
        ~Within() { r_.scopes_.pop_back(); }
        Within(const Within&) = delete;
        Within& operator=(const Within&) = delete;

    private:
        Resolver& r_;
    };

    static bool takesReference(ast::UnaryOp op) {
        return op == ast::UnaryOp::TypeOf || op == ast::UnaryOp::Delete || op == ast::UnaryOp::PreInc ||
               op == ast::UnaryOp::PreDec || op == ast::UnaryOp::PostInc || op == ast::UnaryOp::PostDec;
    }

    static void addBound(const std::string& name, const ast::BindingPattern* pattern,
                         std::vector<std::string>& out) {
        if (!pattern) {
            out.push_back(name);
            return;
        }
        for (std::string& n : ast::patternBoundNames(*pattern)) out.push_back(std::move(n));
    }

    static void add(Names& to, const std::vector<std::string>& names, Declared how) {
        for (const std::string& n : names) to[n] = how;
    }

    static Names lexical(const std::vector<std::string>& names) {
        Names out;
        add(out, names, Declared::Lexical);
        return out;
    }

    // What a function's body, or a program, binds.
    static Names bodyNames(const Statements& body) {
        Names out;
        add(out, ast::getHoistedVarDeclarations(body), Declared::Variable);
        add(out, ast::getScopeDeclarations(body), Declared::Variable);
        add(out, ast::getLexicalDeclarations(body), Declared::Lexical);
        return out;
    }

    Objects crossed(const std::string& name) {
        Objects out;
        if (objects_ == 0 || !isSourceName(name)) return out;
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            const bool binds = it->names.contains(name);
            if (it->isFrame()) {
                if (!binds) continue;
                if (std::find(it->used.begin(), it->used.end(), name) == it->used.end()) it->used.push_back(name);
            }
            if (!it->object.empty()) out.push_back(it->object);
            if (binds) break;
        }
        return out;
    }

    bool isBound(const std::string& name) const {
        return std::any_of(scopes_.begin(), scopes_.end(), [&](const Scope& s) { return s.names.contains(name); });
    }

    bool anyCrossed(const std::vector<std::string>& names) {
        for (const std::string& n : names) {
            if (!crossed(n).empty()) return true;
        }
        return false;
    }

    // ---- references -------------------------------------------------------

    // `make` of the reference the name is: the property of the first object
    // that has it, else the name.
    template <typename Make>
    ExprPtr select(const Objects& objects, size_t at, const std::string& name, Span span, const Make& make) {
        if (at == objects.size()) return make(ident(name, span));
        ExprPtr has = call(ident("__bronze_with_has", span), span, ident(objects[at], span), text(name, span));
        ExprPtr property = make(member(ident(objects[at], span), name, span));
        return choose(std::move(has), std::move(property), select(objects, at + 1, name, span, make), span);
    }

    ExprPtr read(const Objects& objects, const std::string& name, Span span) {
        return select(objects, 0, name, span, [&](ExprPtr reference) {
            if (auto* m = nodeAs<ast::MemberAccess*>(reference.get())) m->object = kept(std::move(m->object), name, span);
            return reference;
        });
    }

    // The object, which strict code has a ReferenceError for if its property
    // went while it was asked for, or a value worked out (9.1.1.2.5, 9.1.1.2.6).
    ExprPtr kept(ExprPtr object, const std::string& name, Span span) {
        if (!strict_) return object;
        return call(ident("__bronze_with_kept", span), span, std::move(object), text(name, span));
    }

    // The object that has the name, or undefined.
    ExprPtr find(const Objects& objects, const std::string& name, Span span) {
        auto c = node<ast::Call>(span);
        c->callee = ident("__bronze_with_find", span);
        c->args.push_back(text(name, span));
        for (const std::string& object : objects) c->args.push_back(ident(object, span));
        return c;
    }

    // `value` is walked already.
    ExprPtr assign(const Objects& objects, const std::string& name, ast::BinaryOp op, ExprPtr value, Span span) {
        const auto logical = [&](ast::BinaryOp plain) {
            return binary(plain, read(objects, name, span),
                          assign(objects, name, ast::BinaryOp::Assign, std::move(value), span), span);
        };
        if (op == ast::BinaryOp::LogicalAndAssign) return logical(ast::BinaryOp::LogicalAnd);
        if (op == ast::BinaryOp::LogicalOrAssign) return logical(ast::BinaryOp::LogicalOr);
        if (op == ast::BinaryOp::NullishAssign) return logical(ast::BinaryOp::NullishCoalescing);

        // The object is found before the value is worked out, and a function
        // around the store keeps both in the order they are written in, a
        // `yield` or `await` in the value included.
        const bool compound = op != ast::BinaryOp::Assign;
        // Strict code asks for the property again once the value is there.
        const bool ahead = compound && strict_;
        const auto stored = [&](bool worksOut) -> ExprPtr {
            if (!worksOut) return ident(kValue, span);
            return binary(ast::compoundAssignBase(op), ident(kOld, span), ident(kValue, span), span);
        };
        ExprPtr found = binary(ast::BinaryOp::StrictNe, ident(kRef, span), node<ast::UndefinedLit>(span), span);
        ExprPtr toObject =
            binary(ast::BinaryOp::Assign, member(kept(ident(kRef, span), name, span), name, span),
                   stored(compound && !ahead), span);
        ExprPtr toBinding = binary(ast::BinaryOp::Assign, ident(name, span), stored(compound && !ahead), span);
        auto returned = node<ast::ReturnStmt>(span);
        returned->value = choose(std::move(found), std::move(toObject), std::move(toBinding), span);

        auto put = node<ast::FunctionExpr>(span);
        put->isArrow = true;
        put->kind = ast::FunctionKind::Arrow;
        put->strict = strict_;
        put->params.push_back(parameter(kRef, span));
        if (compound) put->params.push_back(parameter(kOld, span));
        put->params.push_back(parameter(kValue, span));
        if (ahead) {
            auto works = node<ast::ExprStmt>(span);
            works->expr = binary(ast::BinaryOp::Assign, ident(kValue, span), stored(true), span);
            put->body.push_back(std::move(works));
        }
        put->body.push_back(std::move(returned));

        if (compound) {
            return call(std::move(put), span, find(objects, name, span), read(objects, name, span),
                        std::move(value));
        }
        return call(std::move(put), span, find(objects, name, span), named(name, std::move(value)));
    }

    // `++o.x` and the like in strict code, `reference` being `o.x`:
    // ((ref, value, old) => { old = ++value; <ref kept>.x = value; return old; })(o, <o kept>.x)
    ExprPtr stepped(ExprPtr reference, ast::UnaryOp op, const std::string& name, Span span) {
        auto& property = static_cast<ast::MemberAccess&>(*reference);
        ExprPtr object = ident(static_cast<const ast::Ident&>(*property.object).name, span);
        property.object = kept(std::move(property.object), name, span);

        auto step = node<ast::Unary>(span);
        step->op = op;
        step->operand = ident(kValue, span);
        auto put = node<ast::FunctionExpr>(span);
        put->isArrow = true;
        put->kind = ast::FunctionKind::Arrow;
        put->strict = true;
        for (const char* p : {kRef, kValue, kOld}) put->params.push_back(parameter(p, span));
        const auto run = [&](ExprPtr to, ExprPtr value) {
            auto s = node<ast::ExprStmt>(span);
            s->expr = binary(ast::BinaryOp::Assign, std::move(to), std::move(value), span);
            put->body.push_back(std::move(s));
        };
        run(ident(kOld, span), std::move(step));
        run(member(kept(ident(kRef, span), name, span), name, span), ident(kValue, span));
        put->body.push_back(returning(ident(kOld, span), span));
        return call(std::move(put), span, std::move(object), std::move(reference));
    }

    static ast::Param parameter(const char* name, Span span) {
        ast::Param p;
        p.name = name;
        p.span = span;
        return p;
    }

    // A function found in an object is called with that object as `this`
    // (9.1.1.2.10 WithBaseObject). `require` is left as written: the module
    // graph finds the files of a program by such calls.
    void callee(ExprPtr& e) {
        if (isCallersReference(e.get(), kPrivate) || isCallersReference(e.get(), kSuper)) {
            static_cast<ast::MemberAccess&>(*e).property = "call";
        }
        const auto* id = nodeAs<ast::Ident*>(e.get());
        const Objects objects = id && id->name != "require" ? crossed(id->name) : Objects{};
        if (objects.empty()) {
            if (!id) expr(e);
            return;
        }
        const std::string name = id->name;
        const Span span = e->span;
        e = call(ident("__bronze_with_bind", span), span, receiver(objects, 0, name, span),
                 read(objects, name, span));
    }

    // That object, or undefined where the name is a binding.
    ExprPtr receiver(const Objects& objects, size_t at, const std::string& name, Span span) {
        if (std::none_of(objects.begin(), objects.end(), holdsBindings)) return find(objects, name, span);
        if (at == objects.size()) return node<ast::UndefinedLit>(span);
        ExprPtr has = call(ident("__bronze_with_has", span), span, ident(objects[at], span), text(name, span));
        ExprPtr self = holdsBindings(objects[at]) ? ExprPtr(node<ast::UndefinedLit>(span)) : ident(objects[at], span);
        return choose(std::move(has), std::move(self), receiver(objects, at + 1, name, span), span);
    }

    static bool isOfFrame(ast::Expr* reference) {
        const auto* m = nodeAs<ast::MemberAccess*>(reference);
        const auto* object = m ? nodeAs<ast::Ident*>(m->object.get()) : nullptr;
        return object && hasPrefix(object->name, kFramePrefix);
    }

    // ---- eval, at the call ------------------------------------------------

    // `args` are walked already.
    ExprPtr directEval(std::vector<ExprPtr> args, const ast::EvalSite& site, Span span) {
        const bool hasNewTarget = hasNewTarget_ || site.hasNewTarget;
        std::string scope = writeCaller(site, strict_, hasNewTarget);
        auto caller = node<ast::ArrayLit>(span);
        caller->elements.push_back(nullptr);  // `access`, once it is made
        auto choice = node<ast::SwitchStmt>(span);
        choice->discriminant = ident(kIndex, span);
        const auto answer = [&](size_t index, Statements body) {
            ast::SwitchCase clause;
            clause.test = number(index, span);
            clause.body = std::move(body);
            clause.span = span;
            choice->cases.push_back(std::move(clause));
        };
        const auto answerWith = [&](size_t index, ExprPtr value) {
            Statements body;
            body.push_back(returning(std::move(value), span));
            answer(index, std::move(body));
        };
        answerWith(kThisIndex, node<ast::ThisExpr>(span));
        if (site.newTargetUndefined) answerWith(kNewTargetIndex, node<ast::UndefinedLit>(span));
        else if (hasNewTarget) answerWith(kNewTargetIndex, node<ast::NewTargetExpr>(span));
        for (auto& [index, body] : siteAnswers(site, span)) answer(index, std::move(body));

        std::unordered_set<std::string> seen;
        size_t next = kFirstPrivate + site.privateNames.size();
        bool first = true;
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (!it->object.empty() && !it->isFrame()) {
                scope += it->isVars() ? "|=|" : "|@|";
                first = true;
                caller->elements.push_back(ident(it->object, span));
                continue;
            }
            std::vector<std::string> names;
            for (const auto& [name, how] : it->names) {
                if (isSourceName(name) && !seen.contains(name)) names.push_back(name);
            }
            std::sort(names.begin(), names.end());
            for (const std::string& name : names) {
                seen.insert(name);
                const Declared how = it->names.at(name);
                scope += (first ? "" : ",") + std::string(how == Declared::Variable ? "" : "!") + name;
                first = false;
                answer(next++, accessTo(*it, name, how, span));
            }
        }
        auto access = node<ast::FunctionExpr>(span);
        access->isArrow = true;
        access->kind = ast::FunctionKind::Arrow;
        access->strict = strict_;
        for (const char* p : {kIndex, kWrite, kValue, kHolder}) access->params.push_back(parameter(p, span));
        access->body.push_back(std::move(choice));
        caller->elements.front() = std::move(access);

        const Objects objects = crossed("eval");
        auto c = node<ast::Call>(span);
        c->callee = ident("__bronze_direct_eval", span);
        c->args.push_back(read(objects, "eval", span));
        c->args.push_back(receiver(objects, 0, "eval", span));
        c->args.push_back(text(scope, span));
        c->args.push_back(std::move(caller));
        for (ExprPtr& arg : args) c->args.push_back(std::move(arg));
        return c;
    }

    // What `access` does for one name.
    Statements accessTo(const Scope& scope, const std::string& name, Declared how, Span span) {
        Statements body;
        if (scope.isFrame()) {
            body.push_back(returning(call(ident(kAccess, span), span, number(scope.index.at(name), span),
                                          ident(kWrite, span), ident(kValue, span)),
                                     span));
            return body;
        }
        // The linker, which makes the binding, takes no assignment to it.
        if (how == Declared::Import) {
            auto error = node<ast::NewExpr>(span);
            error->callee = ident("TypeError", span);
            error->args.push_back(text("Assignment to constant variable.", span));
            auto thrown = node<ast::ThrowStmt>(span);
            thrown->value = std::move(error);
            auto written = node<ast::IfStmt>(span);
            written->condition = ident(kWrite, span);
            written->thenBody.push_back(std::move(thrown));
            body.push_back(std::move(written));
            body.push_back(returning(ident(name, span), span));
            return body;
        }
        if (strict_ && name == "arguments") {
            body.push_back(returning(ident(name, span), span));
            return body;
        }
        ExprPtr stored = binary(ast::BinaryOp::Assign, ident(name, span), ident(kValue, span), span);
        body.push_back(returning(choose(ident(kWrite, span), std::move(stored), ident(name, span), span), span));
        return body;
    }

    // ---- eval code --------------------------------------------------------

    void evalCode(Statements& body, const std::string& scope) {
        const Span span = module_.span;
        const Caller caller = readCaller(scope);
        const bool direct = caller.direct;
        hasNewTarget_ = caller.hasNewTarget;
        Statements head;
        if (direct) {
            head.push_back(constant(kCaller, call(ident("__bronze_eval_caller", span), span), span));
            head.push_back(constant(kAccess, handed(0, span), span));
            for (StmtPtr& s : referenceMakers(caller, span)) head.push_back(std::move(s));
            enterScope(scope.substr(caller.end), caller.firstName(), head, span);
        }
        const size_t frames = scopes_.size();
        Names own = bodyNames(body);
        if (!strict_) {
            declareVariables(body, head, span);
            own = lexical(ast::getLexicalDeclarations(body));
        }
        {
            const Within names(*this, std::move(own));
            statements(body);
        }
        takeCallersThis(body, direct, hasNewTarget_, diags_);

        // The names the text turned out to mention.
        for (size_t i = 0; i < frames; ++i) {
            if (!scopes_[i].isFrame()) continue;
            head.insert(head.begin() + 2, constant(scopes_[i].object, frame(scopes_[i], span), span));
        }
        auto inner = node<ast::BlockStmt>(span);
        inner->stmts = std::move(body);
        head.push_back(std::move(inner));
        auto block = node<ast::BlockStmt>(span);
        block->stmts = std::move(head);
        body.clear();
        body.push_back(std::move(block));
    }

    static ExprPtr handed(size_t at, Span span) {
        auto e = node<ast::IndexAccess>(span);
        e->object = ident(kCaller, span);
        e->index = number(at, span);
        return e;
    }

    // Opens the scopes `list` names, which begins with the innermost.
    void enterScope(const std::string& list, size_t name, Statements& head, Span span) {
        std::vector<Scope> inner;
        size_t object = 1;
        for (size_t at = 0; at <= list.size();) {
            const size_t end = std::min(list.find('|', at), list.size());
            const std::string part = list.substr(at, end - at);
            at = end + 1;
            if (part.empty()) continue;
            const std::string ordinal = std::to_string(inner.size());
            Scope s;
            if (part == "@" || part == "=") {
                s.object = (part == "@" ? kObjectPrefix : kVarsPrefix) + ("caller." + ordinal);
                head.push_back(constant(s.object, handed(object++, span), span));
            } else {
                s.object = kFramePrefix + ordinal;
                for (size_t from = 0; from < part.size();) {
                    const size_t comma = std::min(part.find(',', from), part.size());
                    const bool isLexical = part[from] == '!';
                    if (isLexical) ++from;
                    const std::string n = part.substr(from, comma - from);
                    s.names[n] = isLexical ? Declared::Lexical : Declared::Variable;
                    s.index[n] = name++;
                    from = comma + 1;
                }
            }
            inner.push_back(std::move(s));
        }
        objects_ += inner.size();
        scopes_.insert(scopes_.end(), std::make_move_iterator(inner.rbegin()), std::make_move_iterator(inner.rend()));
    }

    // 19.2.1.3: the variables and functions of sloppy eval code are declared
    // in the function around it, unless it has them, and assigned here.
    void declareVariables(Statements& body, Statements& head, Span span) {
        std::vector<std::string> names;
        Statements functions;
        for (StmtPtr& s : body) {
            auto* fn = nodeAs<ast::FunctionDecl*>(s.get());
            if (!fn || fn->name.empty()) continue;
            names.push_back(fn->name);
            const Span at = fn->span;
            ExprPtr value = ast::declaredFunction(*fn);
            functions.push_back(
                declaring(binary(ast::BinaryOp::Assign, ident(names.back(), at), std::move(value), at), at));
            s = node<ast::BlockStmt>(at);
        }
        for (std::string& n : ast::varsToAssignments(body)) names.push_back(std::move(n));
        body.insert(body.begin(), std::make_move_iterator(functions.begin()),
                    std::make_move_iterator(functions.end()));

        std::string missing;
        std::string target;
        for (const std::string& name : names) {
            bool has = false;
            for (auto it = scopes_.rbegin(); it != scopes_.rend() && !has; ++it) {
                if (it->isVars()) {
                    target = it->object;
                    break;
                }
                const auto found = it->names.find(name);
                if (found == it->names.end()) continue;
                has = true;
                if (found->second != Declared::Variable) {
                    diags_.error(span, "Identifier '" + name + "' has already been declared");
                }
            }
            if (!has) missing += (missing.empty() ? "" : ",") + name;
        }
        if (missing.empty()) return;
        ExprPtr owner = target.empty() ? ExprPtr(node<ast::UndefinedLit>(span)) : ident(target, span);
        head.push_back(
            declaring(call(ident("__bronze_eval_declare", span), span, std::move(owner), text(missing, span)), span));
    }

    // `{ __proto__: null, get x() { return access(n); }, set x(v) { access(n, true, v); }, ... }`
    ExprPtr frame(const Scope& scope, Span span) {
        auto object = bareObject(span);
        for (const std::string& name : scope.used) {
            const size_t index = scope.index.at(name);
            for (const ast::AccessorKind kind : {ast::AccessorKind::Getter, ast::AccessorKind::Setter}) {
                auto fn = node<ast::FunctionExpr>(span);
                fn->kind = ast::FunctionKind::Accessor;
                fn->strict = true;
                if (kind == ast::AccessorKind::Getter) {
                    fn->body.push_back(returning(call(ident(kAccess, span), span, number(index, span)), span));
                } else {
                    fn->params.push_back(parameter(kValue, span));
                    fn->body.push_back(statement(call(ident(kAccess, span), span, number(index, span),
                                                      boolean(true, span), ident(kValue, span)),
                                                 span));
                }
                ast::ObjectProp prop;
                prop.key = name;
                prop.accessor = kind;
                prop.value = std::move(fn);
                object->props.push_back(std::move(prop));
            }
        }
        return object;
    }

    // A pattern's targets, and what it evaluates. A declaration's names are
    // its own and only an assignment's are looked for.
    void targets(ast::BindingPattern& pattern, bool assigning) {
        for (ast::PatternElement& e : pattern.elements) {
            expr(e.keyExpr);
            expr(e.target);
            expr(e.defaultValue);
            if (e.pattern) targets(*e.pattern, assigning);
            if (!assigning) continue;
            const Objects objects = crossed(e.name);
            if (objects.empty()) continue;
            const std::string name = std::exchange(e.name, std::string());
            if (e.defaultValue) e.defaultValue = named(name, std::move(e.defaultValue));
            e.target = target(objects, name, e.span);
        }
    }

    // A property reference that stores where the name is: of the object found,
    // or of one whose setter assigns the name.
    ExprPtr target(const Objects& objects, const std::string& name, Span span) {
        auto set = node<ast::FunctionExpr>(span);
        set->kind = ast::FunctionKind::Accessor;
        set->strict = strict_;
        set->params.push_back(parameter(kValue, span));
        set->body.push_back(
            statement(binary(ast::BinaryOp::Assign, ident(name, span), ident(kValue, span), span), span));
        auto holder = node<ast::ObjectLit>(span);
        ast::ObjectProp prop;
        prop.key = name;
        prop.accessor = ast::AccessorKind::Setter;
        prop.value = std::move(set);
        holder->props.push_back(std::move(prop));
        return member(binary(ast::BinaryOp::NullishCoalescing, find(objects, name, span), std::move(holder), span),
                      name, span);
    }

    // ---- statements -------------------------------------------------------

    void statements(Statements& stmts) {
        std::vector<std::string> vars;
        std::vector<std::string>* const outer = vars_;
        size_t opened = 0;
        for (StmtPtr& s : stmts) {
            stmt(s);
            if (const auto script = strictFrom_.find(s.get()); script != strictFrom_.end()) strict_ = script->second;
            const std::string* object = objectBinding(s.get());
            if (!object) continue;
            scopes_.push_back(Scope{*object, {}, {}, {}});
            ++objects_;
            ++opened;
            vars_ = &vars;
        }
        for (; opened > 0; --opened) {
            scopes_.pop_back();
            --objects_;
        }
        vars_ = outer;
        if (vars.empty()) return;
        // The variables whose declarations became assignments are declared in
        // front of the statement instead, where the function has them anyway.
        Statements declared;
        for (const std::string& name : vars) {
            auto decl = node<ast::VarDecl>(stmts.front()->span);
            decl->isVar = true;
            decl->name = name;
            declared.push_back(std::move(decl));
        }
        stmts.insert(stmts.begin(), std::make_move_iterator(declared.begin()),
                     std::make_move_iterator(declared.end()));
    }

    // Variables declared here and stored to by other means.
    void declareAhead(std::vector<std::string> names) {
        if (!vars_) return;
        for (std::string& n : names) vars_->push_back(std::move(n));
    }

    // An initializer of a `var` stores where the name is found, which may be
    // the object (14.3.2.1).
    void variable(StmtPtr& s, ast::VarDecl& decl) {
        expr(decl.init);
        std::vector<std::string> names;
        if (decl.isVar && decl.init) addBound(decl.name, decl.pattern.get(), names);
        if (!anyCrossed(names)) {
            if (decl.pattern) targets(*decl.pattern, false);
            return;
        }
        const Span span = decl.span;
        ExprPtr stored = store(decl.name, std::move(decl.pattern), std::move(decl.init), span);
        declareAhead(std::move(names));
        s = declaring(std::move(stored), span);
    }

    // The body of a function or a program, which sloppy eval code in it can
    // give variables: its names are the body's own, and the rest are asked of
    // the object the variables go to.
    void inVarScope(Statements& body, Names names) {
        if (strict_ || !callsEval(body)) {
            const Within scope(*this, std::move(names));
            return statements(body);
        }
        const std::string vars = kVarsPrefix + std::to_string(fileId_) + "." + std::to_string(nextVars_++);
        scopes_.push_back(Scope{vars, {}, {}, {}});
        ++objects_;
        {
            const Within scope(*this, std::move(names));
            statements(body);
        }
        scopes_.pop_back();
        --objects_;
        const Span span = body.front()->span;
        body.insert(body.begin(), constant(vars, bareObject(span), span));
    }

    // `value` into a name or a pattern of names, some of them looked for in an
    // object.
    ExprPtr store(const std::string& name, ast::PatternPtr pattern, ExprPtr value, Span span) {
        if (!pattern) return assign(crossed(name), name, ast::BinaryOp::Assign, std::move(value), span);
        targets(*pattern, true);
        auto d = node<ast::DestructuringAssign>(span);
        d->pattern = std::move(pattern);
        d->value = std::move(value);
        return d;
    }

    // `for (x of xs) body` with an `x` to be looked for is
    // `for (const each of xs) { x = each; { body } }`.
    template <typename Loop>
    void head(Loop& loop, ExprPtr& iterated, bool lexical) {
        expr(iterated);
        std::vector<std::string> names;
        addBound(loop.name, loop.pattern.get(), names);
        if (lexical || !anyCrossed(names)) {
            const Within scope(*this, lexical ? Resolver::lexical(names) : Names{});
            if (loop.pattern) targets(*loop.pattern, false);
            list(loop.body);
            return;
        }
        const Span span = iterated->span;
        const std::string each = "witheach." + std::to_string(fileId_) + "." + std::to_string(nextEach_++);
        list(loop.body);
        ExprPtr stored = store(loop.name, std::move(loop.pattern), ident(each, span), span);
        auto rest = node<ast::BlockStmt>(loop.span);
        rest->stmts = std::move(loop.body);
        loop.body.clear();
        loop.body.push_back(statement(std::move(stored), span));
        loop.body.push_back(std::move(rest));
        if (loop.isVar) declareAhead(std::move(names));
        loop.name = each;
        loop.pattern.reset();
        loop.isVar = false;
        loop.isConst = true;
    }

    void functionBody(std::vector<ast::Param>& params, Statements& body, const std::string& ownName, bool isArrow,
                      bool strict) {
        std::vector<std::string> bound;
        for (const ast::Param& p : params) addBound(p.name, p.pattern.get(), bound);
        if (!isArrow) bound.push_back("arguments");
        // Eval code in a parameter's default declares its variables outside
        // the parameters, which they may then not be named as (10.2.11 step
        // 20, 19.2.1.3 step 3.d).
        Names ofParameters;
        if (!ownName.empty()) ofParameters[ownName] = Declared::Variable;
        Names names = ofParameters;
        add(ofParameters, bound, Declared::Lexical);
        add(names, bound, Declared::Variable);
        for (const auto& [name, how] : bodyNames(body)) names[name] = how;

        const bool outerStrict = std::exchange(strict_, strict);
        const bool outerNewTarget = std::exchange(hasNewTarget_, hasNewTarget_ || !isArrow);
        std::vector<std::string>* const outerVars = std::exchange(vars_, nullptr);
        {
            const Within scope(*this, std::move(ofParameters));
            for (ast::Param& p : params) {
                expr(p.defaultValue);
                if (p.pattern) targets(*p.pattern, false);
            }
        }
        inVarScope(body, std::move(names));
        vars_ = outerVars;
        hasNewTarget_ = outerNewTarget;
        strict_ = outerStrict;
    }

    void classBody(const std::string& name, ExprPtr& superClass, std::string& superName,
                   std::vector<ast::ClassMethod>& methods) {
        const Within scope(*this, name.empty() ? Names{} : Names{{name, Declared::Lexical}});
        const bool outerStrict = std::exchange(strict_, true);
        expr(superClass);
        // The written name of the parent says nothing where an object may
        // answer for it.
        if (superClass && objects_ > 0) superName.clear();
        for (ast::ClassMethod& method : methods) children(method);
        strict_ = outerStrict;
    }

    ast::Module& module_;
    DiagnosticSink& diags_;
    std::unordered_map<const ast::Stmt*, bool> strictFrom_;  // Module::scriptStrictness
    bool hasNewTarget_ = false;
    size_t nextVars_ = 0;
    std::vector<Scope> scopes_;
    size_t objects_ = 0;  // how many of them are objects
    // Where the variables of the innermost `with` of this function go.
    std::vector<std::string>* vars_ = nullptr;
    bool strict_ = false;
    uint16_t fileId_ = 0;
    size_t nextEach_ = 0;
};

}  // namespace

StmtPtr makeStatement(ExprPtr object, Statements body, const std::string& ordinal, Span span) {
    const Span at = object->span;
    auto decl = node<ast::VarDecl>(at);
    decl->isConst = true;
    decl->name = kObjectPrefix + ordinal;
    decl->init = call(ident("__bronze_with_object", at), at, std::move(object));
    auto inner = node<ast::BlockStmt>(span);
    inner->stmts = std::move(body);
    auto block = node<ast::BlockStmt>(span);
    block->isWith = true;
    block->stmts.push_back(std::move(decl));
    block->stmts.push_back(std::move(inner));
    return block;
}

const std::string* objectBinding(const ast::Stmt* s) {
    const auto* decl = ast::exactAs<const ast::VarDecl*>(s);
    return decl && decl->name.rfind(kObjectPrefix, 0) == 0 ? &decl->name : nullptr;
}

bool namesEval(const ast::Call& call) {
    const auto* callee = ast::exactAs<const ast::Ident*>(call.callee.get());
    return callee && callee->name == "eval" && !call.optional;
}

bool isStrictScope(const std::string& evalCode) {
    return readCaller(evalCode).strict;
}

void resolveNames(ast::Module& module, uint16_t fileId, DiagnosticSink& diags) {
    Resolver(module, fileId, diags).run();
    rebindableFunctionsToVars(module.body);
    module.hasOpenNames = false;
}

}  // namespace bronze::with_scope
