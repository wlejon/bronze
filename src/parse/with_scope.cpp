#include "parse/with_scope.h"

#include <iterator>
#include <memory>
#include <unordered_set>
#include <utility>

#include "ast/mutate.h"
#include "ast/queries.h"

namespace bronze::with_scope {

namespace {

using ast::ExprPtr;
using ast::nodeAs;
using ast::StmtPtr;
using Statements = std::vector<StmtPtr>;

constexpr const char* kObjectPrefix = "withobj.";
constexpr const char* kRef = "with.ref";
constexpr const char* kOld = "with.old";
constexpr const char* kValue = "with.value";

template <typename T>
std::unique_ptr<T> node(Span span) {
    auto n = std::make_unique<T>();
    n->span = span;
    return n;
}

ExprPtr ident(const std::string& name, Span span) {
    auto id = node<ast::Ident>(span);
    id->name = name;
    return id;
}

ExprPtr text(const std::string& value, Span span) {
    auto lit = node<ast::StringLit>(span);
    lit->value = value;
    return lit;
}

ExprPtr member(ExprPtr object, const std::string& name, Span span) {
    auto m = node<ast::MemberAccess>(span);
    m->object = std::move(object);
    m->property = name;
    return m;
}

ExprPtr binary(ast::BinaryOp op, ExprPtr lhs, ExprPtr rhs, Span span) {
    auto b = node<ast::Binary>(span);
    b->op = op;
    b->lhs = std::move(lhs);
    b->rhs = std::move(rhs);
    b->parenthesized = true;
    return b;
}

ExprPtr choose(ExprPtr condition, ExprPtr then, ExprPtr otherwise, Span span) {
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

StmtPtr statement(ExprPtr e, Span span) {
    auto s = node<ast::ExprStmt>(span);
    s->expr = std::move(e);
    return s;
}

bool isAnonymousFunction(const ast::Expr* e) {
    if (const auto* fn = dynamic_cast<const ast::FunctionExpr*>(e)) return fn->name.empty();
    if (const auto* cls = dynamic_cast<const ast::ClassExpr*>(e)) return cls->name.empty();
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
    Resolver(bool strict, uint16_t fileId) : strict_(strict), fileId_(fileId) {}

    void run(Statements& body) { list(body); }

    void expr(ExprPtr& e) override {
        if (!e) return;
        const Span span = e->span;
        if (const auto* id = nodeAs<ast::Ident*>(e.get())) {
            const std::string name = id->name;
            if (const Objects objects = crossed(name); !objects.empty()) e = read(objects, name, span);
        } else if (auto* unary = nodeAs<ast::Unary*>(e.get()); unary && takesReference(unary->op)) {
            const auto* target = nodeAs<ast::Ident*>(unary->operand.get());
            const Objects objects = target ? crossed(target->name) : Objects{};
            if (objects.empty()) return children(*e);
            const std::string name = target->name;
            const ast::UnaryOp op = unary->op;
            e = select(objects, 0, name, span, [&](ExprPtr reference) -> ExprPtr {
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
            callee(c->callee);
            for (ExprPtr& arg : c->args) expr(arg);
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
            const Within scope(*this, ast::getScopeDeclarations(loop->init));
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
            const Within scope(*this, names);
            for (ast::SwitchCase& clause : sw->cases) {
                expr(clause.test);
                statements(clause.body);
            }
        } else if (auto* attempt = nodeAs<ast::TryStmt*>(s.get())) {
            list(attempt->body);
            {
                std::vector<std::string> names = ast::getScopeDeclarations(attempt->catchBody);
                if (attempt->hasCatchParam) addBound(attempt->catchName, attempt->catchPattern.get(), names);
                const Within scope(*this, names);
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
        const Within scope(*this, ast::getScopeDeclarations(stmts));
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

    // One scope: the names it binds, or the object of a `with`.
    struct Scope {
        std::string object;
        std::unordered_set<std::string> names;
    };

    class Within {
    public:
        Within(Resolver& r, const std::vector<std::string>& names) : r_(r) {
            r_.scopes_.push_back(Scope{std::string(), std::unordered_set<std::string>(names.begin(), names.end())});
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

    Objects crossed(const std::string& name) const {
        Objects out;
        if (objects_ == 0 || !isSourceName(name)) return out;
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (!it->object.empty()) {
                out.push_back(it->object);
            } else if (it->names.contains(name)) {
                break;
            }
        }
        return out;
    }

    bool anyCrossed(const std::vector<std::string>& names) const {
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
        return select(objects, 0, name, span, [](ExprPtr reference) { return reference; });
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
        const auto stored = [&]() -> ExprPtr {
            if (!compound) return ident(kValue, span);
            return binary(ast::compoundAssignBase(op), ident(kOld, span), ident(kValue, span), span);
        };
        ExprPtr found = binary(ast::BinaryOp::StrictNe, ident(kRef, span), node<ast::UndefinedLit>(span), span);
        ExprPtr toObject =
            binary(ast::BinaryOp::Assign, member(ident(kRef, span), name, span), stored(), span);
        ExprPtr toBinding = binary(ast::BinaryOp::Assign, ident(name, span), stored(), span);
        auto returned = node<ast::ReturnStmt>(span);
        returned->value = choose(std::move(found), std::move(toObject), std::move(toBinding), span);

        auto put = node<ast::FunctionExpr>(span);
        put->isArrow = true;
        put->kind = ast::FunctionKind::Arrow;
        put->strict = strict_;
        put->params.push_back(parameter(kRef, span));
        if (compound) put->params.push_back(parameter(kOld, span));
        put->params.push_back(parameter(kValue, span));
        put->body.push_back(std::move(returned));

        if (compound) {
            return call(std::move(put), span, find(objects, name, span), read(objects, name, span),
                        std::move(value));
        }
        return call(std::move(put), span, find(objects, name, span), named(name, std::move(value)));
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
        const auto* id = nodeAs<ast::Ident*>(e.get());
        const Objects objects = id && id->name != "require" ? crossed(id->name) : Objects{};
        if (objects.empty()) {
            if (!id) expr(e);
            return;
        }
        const std::string name = id->name;
        const Span span = e->span;
        e = call(ident("__bronze_with_bind", span), span, find(objects, name, span), read(objects, name, span));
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
            const std::string* object = objectBinding(s.get());
            if (!object) continue;
            scopes_.push_back(Scope{*object, {}});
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
        s = statement(std::move(stored), span);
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
            if (!lexical) names.clear();
            const Within scope(*this, names);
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
        std::vector<std::string> names = ast::getScopeDeclarations(body);
        for (std::string& n : ast::getHoistedVarDeclarations(body)) names.push_back(std::move(n));
        for (const ast::Param& p : params) addBound(p.name, p.pattern.get(), names);
        if (!ownName.empty()) names.push_back(ownName);
        if (!isArrow) names.push_back("arguments");

        const Within scope(*this, names);
        const bool outerStrict = std::exchange(strict_, strict);
        std::vector<std::string>* const outerVars = std::exchange(vars_, nullptr);
        for (ast::Param& p : params) {
            expr(p.defaultValue);
            if (p.pattern) targets(*p.pattern, false);
        }
        statements(body);
        vars_ = outerVars;
        strict_ = outerStrict;
    }

    void classBody(const std::string& name, ExprPtr& superClass, std::string& superName,
                   std::vector<ast::ClassMethod>& methods) {
        const Within scope(*this, name.empty() ? std::vector<std::string>{} : std::vector<std::string>{name});
        const bool outerStrict = std::exchange(strict_, true);
        expr(superClass);
        // The written name of the parent says nothing where an object may
        // answer for it.
        if (superClass && objects_ > 0) superName.clear();
        for (ast::ClassMethod& method : methods) children(method);
        strict_ = outerStrict;
    }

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
    block->stmts.push_back(std::move(decl));
    block->stmts.push_back(std::move(inner));
    return block;
}

const std::string* objectBinding(const ast::Stmt* s) {
    const auto* decl = dynamic_cast<const ast::VarDecl*>(s);
    return decl && decl->name.rfind(kObjectPrefix, 0) == 0 ? &decl->name : nullptr;
}

void resolveNames(Statements& body, bool strict, uint16_t fileId) { Resolver(strict, fileId).run(body); }

}  // namespace bronze::with_scope
