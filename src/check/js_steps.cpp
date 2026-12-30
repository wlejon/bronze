#include "check/js_later.h"
#include "check/js_steps_class.h"
#include "check/js_steps_descriptors.h"

#include "ast/queries.h"

#include <functional>
#include <optional>
#include <set>
#include <utility>

namespace bronze::check::js_steps {

namespace {

// How many elements or properties a literal is made with in one operation; one
// of more is made empty and filled.
constexpr size_t kMostAtOnce = 64;

class Translation final : private Defining {
public:
    Translation(const Source& source, Steps& out) : Defining(out, source), source_(source) { strict_ = source.strict; }

    void run() {
        out_.scope = reg();
        out_.self = reg();
        out_.newTarget = reg();
        for (size_t i = 0; i < source_.params->size(); ++i) out_.arguments.push_back(reg());
        scope_ = out_.scope;
        // The first step is the entry, and one a throw goes to may be made before any other.
        Place start;
        here(start);
        enter();
        statements(*source_.body);
        if (open() && source_.constructs == Source::OfDerived) give2(Do::Return, {give(Do::Read, {scope_}, "this")});
        else if (open()) give(Do::Return, {literal(Literal::Undefined)});
        for (Step& s : out_.steps) {
            if (s.what == Do::Jump && s.next == kNone) throw Unsupported{"a jump that goes nowhere"};
        }
    }

private:
    // -- scopes ---------------------------------------------------------------------
    Reg closure(const ast::Node& function, const std::string& name) override {
        Step s;
        s.what = Do::Closure;
        s.in = {scope_};
        s.function = &function;
        s.text = name;
        s.out = reg();
        const Reg out = s.out;
        add(std::move(s));
        return out;
    }

    // The names a list of statements declares for itself (8.2.6), and its functions made
    // (14.2.3 BlockDeclarationInstantiation). The `var` a function in a block of
    // sloppy code has too is in the source here (parse/block_functions.h).
    void declare(const std::vector<ast::StmtPtr>& list) {
        std::vector<const ast::Stmt*> all;
        for (const ast::StmtPtr& s : list) all.push_back(s.get());
        declare(all);
    }
    void declare(const std::vector<const ast::Stmt*>& list) {
        std::vector<std::string> names;
        std::vector<bool> immutable;
        std::vector<const ast::FunctionDecl*> functions;
        const auto name = [&](const std::string& n, bool fixed) {
            const auto at = std::find(names.begin(), names.end(), n);
            if (at != names.end()) return;
            names.push_back(n);
            immutable.push_back(fixed);
        };
        for (const ast::Stmt* s : list) {
            if (const auto* v = dynamic_cast<const ast::VarDecl*>(s)) {
                if (v->isUsing || v->isAwaitUsing) throw Unsupported{"`using`"};
                if (v->isVar) continue;
                if (v->pattern) {
                    for (const std::string& n : ast::patternBoundNames(*v->pattern)) name(n, v->isConst);
                } else {
                    name(v->name, v->isConst);
                }
            } else if (const auto* f = dynamic_cast<const ast::FunctionDecl*>(s)) {
                name(f->name, false);
                functions.push_back(f);
            } else if (const auto* c = dynamic_cast<const ast::ClassDecl*>(s)) {
                name(c->name, false);
            }
        }
        if (names.empty()) return;
        scope_ = record(std::move(names), std::move(immutable));
        // The last of a name is the one it has.
        for (size_t i = 0; i < functions.size(); ++i) {
            bool last = true;
            for (size_t j = i + 1; j < functions.size(); ++j) last = last && functions[j]->name != functions[i]->name;
            if (last) initialize(functions[i]->name, closure(*functions[i], functions[i]->name));
        }
    }

    static bool isInert(const ast::Expr* e) {
        if (const auto* list = dynamic_cast<const ast::ArrayLit*>(e)) {
            return std::all_of(list->elements.begin(), list->elements.end(), [](const ast::ExprPtr& x) { return isInert(x.get()); });
        }
        return !e || dynamic_cast<const ast::NumberLit*>(e) || dynamic_cast<const ast::StringLit*>(e) || dynamic_cast<const ast::BoolLit*>(e) ||
               dynamic_cast<const ast::NullLit*>(e) || dynamic_cast<const ast::UndefinedLit*>(e);
    }
    // Whether giving an object those of a class runs no code
    static bool areInert(const std::vector<ast::ClassMethod>& elements) {
        return std::all_of(elements.begin(), elements.end(), [](const ast::ClassMethod& m) { return !m.isField || m.isStatic || (!m.keyExpr && isInert(m.init.get())); });
    }

    // 10.2.11 FunctionDeclarationInstantiation.
    void enter() {
        bool plain = true;
        std::vector<std::string> names;
        for (const ast::Param& p : *source_.params) {
            // It is given an array of what is left (15.1.3).
            out_.rest = out_.rest || p.isRest;
            plain = plain && !p.defaultValue && !p.pattern;
            for (const std::string& n : p.pattern ? ast::patternBoundNames(*p.pattern) : std::vector<std::string>{p.name}) {
                if (std::find(names.begin(), names.end(), n) != names.end()) throw Unsupported{"two parameters of one name"};
                names.push_back(n);
            }
        }
        // Bound before the parameters are, and as they are (10.2.11 step 22).
        const bool hasList = !source_.isArrow && !source_.isTop && ast::usesArguments(*source_.params, *source_.body);
        if (hasList) names.push_back("arguments");
        const std::vector<std::string> params = names;
        // Whether nothing can tell that the elements of a new object are there only after the parameters are bound,
        // as they are compiled: making them runs no code, and what binds the parameters has no `this`.
        const bool unseen = !plain && source_.constructs == Source::OfBase && !source_.classes.empty() && areInert(*source_.classes.back()) &&
                            !ast::usesThis(*source_.params, std::vector<ast::StmtPtr>{});
        // `this` is a binding of the function's scope (9.1.1.3), which an arrow has none of.
        if (!source_.isArrow) {
            scope_ = record({"this", "new.target"}, {true, true});
            initialize("new.target", out_.newTarget);
            // A derived constructor's has no value until `super()` returns one.
            if (source_.constructs != Source::OfDerived) initialize("this", out_.self);
            // 10.2.2 step 6: before the parameters are bound.
            if (source_.constructs == Source::OfBase && !unseen) instanceElements(out_.self);
        }
        std::vector<std::string> vars = ast::getHoistedVarDeclarations(*source_.body);
        if (plain) {
            for (const std::string& v : vars) {
                if (std::find(names.begin(), names.end(), v) == names.end()) names.push_back(v);
            }
        }
        if (!names.empty()) {
            scope_ = record(names, std::vector<bool>(names.size(), false));
            for (size_t i = plain ? params.size() : names.size(); i < names.size(); ++i) initialize(names[i], literal(Literal::Undefined));
        }
        if (hasList) initialize("arguments", out_.list = reg());
        for (size_t i = 0; i < source_.params->size(); ++i) {
            const ast::Param& p = (*source_.params)[i];
            Reg value = out_.arguments[i];
            if (p.defaultValue) {
                const Reg given = value;
                value = reg();
                moveTo(value, given);
                const At is = test(give(Do::IsUndefined, {given}));
                moveTo(value, p.pattern ? this->value(*p.defaultValue) : named(*p.defaultValue, p.name));
                Place on;
                go(on);
                otherwise(is);
                here(on);
            }
            if (p.pattern) pattern(*p.pattern, value, Into::New);
            else initialize(p.name, value);
        }
        if (unseen) instanceElements(out_.self);
        // With a default or a pattern among them the parameters are a scope of their own, and
        // a `var` of the body with a parameter's name starts as that is.
        if (!plain && !vars.empty()) {
            std::vector<Reg> starts;
            for (const std::string& v : vars) {
                const bool isParam = std::find(params.begin(), params.end(), v) != params.end();
                starts.push_back(isParam ? give(Do::Read, {scope_}, v) : literal(Literal::Undefined));
            }
            scope_ = record(vars, std::vector<bool>(vars.size(), false));
            for (size_t i = 0; i < vars.size(); ++i) initialize(vars[i], starts[i]);
        }
        // Before the body's functions are made, which nothing can tell.
        suspendAtStart();
        declare(*source_.body);
    }

    // -- statements ---------------------------------------------------------------------
    void block(const std::vector<ast::StmtPtr>& list) override {
        const Reg was = scope_;
        declare(list);
        statements(list);
        scope_ = was;
    }
    void statements(const std::vector<ast::StmtPtr>& list) {
        const auto first = reachedFirstBy(list);
        for (const ast::StmtPtr& s : list) {
            if (!open_) return;  // nothing leads there
            if (const auto at = first.find(s.get()); at != first.end()) {
                for (const ast::FunctionDecl* f : at->second) {
                    Step reaches;
                    reaches.what = Do::Reaches;
                    reaches.function = f;
                    add(std::move(reaches));
                }
            }
            statement(*s, {});
        }
    }

    void statement(const ast::Stmt& stmt, std::vector<std::string> labels) {
        span_ = stmt.span;
        if (const auto* s = dynamic_cast<const ast::ExprStmt*>(&stmt)) {
            if (s->expr) value(*s->expr);
        } else if (const auto* v = dynamic_cast<const ast::VarDecl*>(&stmt)) {
            variable(*v);
        } else if (const auto* cls = dynamic_cast<const ast::ClassDecl*>(&stmt)) {
            initialize(cls->name, defined(*cls, cls->name));
        } else if (dynamic_cast<const ast::FunctionDecl*>(&stmt) || dynamic_cast<const ast::DebuggerStmt*>(&stmt)) {
            // Made when its scope was entered.
        } else if (const auto* b = dynamic_cast<const ast::BlockStmt*>(&stmt)) {
            labeled(labels, [&] { block(b->stmts); });
        } else if (const auto* i = dynamic_cast<const ast::IfStmt*>(&stmt)) {
            labeled(labels, [&] {
                const At is = test(truth(*i->condition));
                Place on;
                block(i->thenBody);
                go(on);
                otherwise(is);
                block(i->elseBody);
                here(on);
            });
        } else if (const auto* r = dynamic_cast<const ast::ReturnStmt*>(&stmt)) {
            const Reg result = r->value ? value(*r->value) : literal(Literal::Undefined);
            if (r->value && isGenerator_) return returnsAwaited(result);
            const Context was = context();
            leave(0);
            if (open_ && source_.constructs == Source::OfDerived) returnFromDerived(result);
            else if (open_) give2(Do::Return, {result});
            restore(was);
        } else if (const auto* t = dynamic_cast<const ast::ThrowStmt*>(&stmt)) {
            give2(Do::Throw, {value(*t->value)});
        } else if (const auto* l = dynamic_cast<const ast::LabeledStmt*>(&stmt)) {
            labels.push_back(l->label);
            statement(*l->body, std::move(labels));
        } else if (const auto* j = dynamic_cast<const ast::BreakStmt*>(&stmt)) {
            jump(j->label, false);
        } else if (const auto* c = dynamic_cast<const ast::ContinueStmt*>(&stmt)) {
            jump(c->label, true);
        } else if (const auto* w = dynamic_cast<const ast::WhileStmt*>(&stmt)) {
            loop(labels, w->condition.get(), true, nullptr, w->body, {});
        } else if (const auto* d = dynamic_cast<const ast::DoWhileStmt*>(&stmt)) {
            loop(labels, d->condition.get(), false, nullptr, d->body, {});
        } else if (const auto* f = dynamic_cast<const ast::ForStmt*>(&stmt)) {
            forLoop(labels, *f);
        } else if (const auto* t2 = dynamic_cast<const ast::TryStmt*>(&stmt)) {
            labeled(labels, [&] { tried(*t2); });
        } else if (const auto* sw = dynamic_cast<const ast::SwitchStmt*>(&stmt)) {
            switched(labels, *sw);
        } else if (const auto* of = dynamic_cast<const ast::ForOfStmt*>(&stmt)) {
            forOf(labels, *of);
        } else if (const auto* in = dynamic_cast<const ast::ForInStmt*>(&stmt)) {
            forIn(labels, *in);
        } else {
            throw Unsupported{"a statement of another kind"};
        }
    }

    void labeled(const std::vector<std::string>& labels, const std::function<void()>& body) {
        if (labels.empty()) return body();
        Place after;
        Around a;
        a.labels = labels;
        a.after = &after;
        push(std::move(a));
        body();
        pop();
        reach(after);
    }

    void variable(const ast::VarDecl& v) {
        if (v.isUsing || v.isAwaitUsing) throw Unsupported{"`using`"};
        if (v.pattern) return pattern(*v.pattern, value(*v.init), v.isVar ? Into::Var : Into::New);
        if (v.isVar) {
            // The name is found before the value (14.3.2.1), and is one of the function's.
            if (v.init) give2Text(Do::Write, {scope_, named(*v.init, v.name)}, v.name);
            return;
        }
        initialize(v.name, v.init ? named(*v.init, v.name) : literal(Literal::Undefined));
    }

    void loop(const std::vector<std::string>& labels, const ast::Expr* condition, bool conditionFirst, const ast::Expr* update,
              const std::vector<ast::StmtPtr>& body, const std::function<void()>& eachPass) {
        Place top, again, after;
        here(top, true);
        At leaves = kNone;
        if (conditionFirst && condition) leaves = test(truth(*condition));
        Around a;
        a.labels = labels;
        a.isLoop = a.breaks = true;
        a.after = &after;
        a.again = &again;
        push(std::move(a));
        block(body);
        pop();
        if (open_ || !again.from.empty()) {
            here(again);
            if (eachPass) eachPass();
            if (update) value(*update);
            if (!conditionFirst && condition) leaves = test(truth(*condition));
            go(top);
        }
        if (leaves != kNone) {
            otherwise(leaves);
            here(after);
        } else {
            reach(after);
        }
    }

    // 14.7.4: the head's `let`s are copied for each pass.
    void forLoop(const std::vector<std::string>& labels, const ast::ForStmt& f) {
        const Reg was = scope_;
        declare(f.init);
        for (const ast::StmtPtr& s : f.init) statement(*s, {});
        const bool copied = std::any_of(f.init.begin(), f.init.end(), [](const ast::StmtPtr& s) {
            const auto* v = dynamic_cast<const ast::VarDecl*>(s.get());
            return v && !v->isVar && !v->isConst;
        });
        // One register holds the record of the pass, whichever that is.
        Reg pass = scope_;
        if (copied) {
            pass = reg();
            moveTo(pass, give(Do::CopyRecord, {scope_}));
            scope_ = pass;
        }
        loop(labels, f.condition.get(), true, f.update.get(), f.body, [&] {
            if (copied) moveTo(pass, give(Do::CopyRecord, {pass}));
        });
        scope_ = was;
    }

    // 14.12.4: the tests in order, until one is the value; then every body from
    // there on. `default` is where no test was.
    void switched(const std::vector<std::string>& labels, const ast::SwitchStmt& s) {
        const Reg on = value(*s.discriminant);
        const Reg was = scope_;
        // One scope of them all, and there before the tests.
        std::vector<const ast::Stmt*> all;
        for (const ast::SwitchCase& c : s.cases) {
            for (const ast::StmtPtr& st : c.body) all.push_back(st.get());
        }
        declare(all);
        std::vector<Place> bodies(s.cases.size());
        Place after;
        size_t byDefault = s.cases.size();
        for (size_t i = 0; i < s.cases.size(); ++i) {
            if (!s.cases[i].test) {
                byDefault = i;
                continue;
            }
            const At is = test(perform("strict equal", {on, value(*s.cases[i].test)}));
            go(bodies[i]);
            otherwise(is);
        }
        go(byDefault < s.cases.size() ? bodies[byDefault] : after);
        Around a;
        a.labels = labels;
        a.breaks = true;
        a.after = &after;
        push(std::move(a));
        for (size_t i = 0; i < s.cases.size(); ++i) {
            reach(bodies[i]);
            if (open_) statements(s.cases[i].body);
        }
        pop();
        reach(after);
        scope_ = was;
    }

    // 14.15.3
    void tried(const ast::TryStmt& t) {
        const Context outer = context();
        Place after, threw, catches;
        const Reg pending = reg(), caught = reg();
        if (t.hasFinally) {
            Around a;
            a.kind = Around::Finally;
            a.body = &t.finallyBody;
            push(std::move(a));
        }
        // A throw goes to a step made first, which goes on where its code is.
        const At toFinally = t.hasFinally ? landing(threw) : kNone;
        const At toCatch = t.hasCatch ? landing(catches) : kNone;
        const auto guarded = [&](At handler, Reg into) {
            handler_ = handler;
            thrown_ = into;
        };
        if (t.hasCatch) guarded(toCatch, caught);
        else guarded(toFinally, pending);
        block(t.body);
        if (t.hasFinally) guarded(toFinally, pending);
        else guarded(outer.handler, outer.thrown);
        Place done;
        go(done);
        if (t.hasCatch) {
            here(catches);
            const Reg was = scope_;
            if (t.catchPattern) {
                std::vector<std::string> names = ast::patternBoundNames(*t.catchPattern);
                std::vector<bool> immutable(names.size(), false);
                scope_ = record(std::move(names), std::move(immutable));
                pattern(*t.catchPattern, caught, Into::New);
            } else if (t.hasCatchParam) {
                scope_ = record({t.catchName}, {false});
                initialize(t.catchName, caught);
            }
            block(t.catchBody);
            scope_ = was;
            go(done);
        }
        if (!t.hasFinally) {
            restore(outer);
            return reach(done);
        }
        pop();
        restore(outer);
        if (!done.from.empty()) {
            here(done);
            block(t.finallyBody);
            go(after);
        }
        here(threw);
        block(t.finallyBody);
        if (open_) give2(Do::Throw, {pending});
        reach(after);
    }

    // -- expressions -------------------------------------------------------------------------
    Reg truth(const ast::Expr& e) { return perform("to boolean", {value(e)}); }

    // 8.4.5: a function without a name of its own takes the binding's.
    Reg named(const ast::Expr& e, const std::string& name) override {
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e); f && f->name.empty()) return closure(*f, name);
        if (isAnonymousClass(e)) return defined(e, name);
        return value(e);
    }

    Reg value(const ast::Expr& e) override {
        const Span was = std::exchange(span_, e.span);
        const Reg r = valueOf(e);
        span_ = was;
        return r;
    }
    Reg valueOf(const ast::Expr& e) {
        if (!std::exchange(inChain_, false) && ast::containsOptionalLink(e)) {
            return chained(Literal::Undefined, [&] {
                inChain_ = true;
                return valueOf(e);
            });
        }
        if (const auto* n = dynamic_cast<const ast::NumberLit*>(&e)) return literal(Literal::Number, {}, n->value);
        if (const auto* s = dynamic_cast<const ast::StringLit*>(&e)) return string(s->value);
        if (const auto* b = dynamic_cast<const ast::BoolLit*>(&e)) return literal(b->value ? Literal::True : Literal::False);
        if (const auto* i = dynamic_cast<const ast::BigIntLit*>(&e)) return literal(Literal::BigInt, i->digits);
        if (dynamic_cast<const ast::NullLit*>(&e)) return literal(Literal::Null);
        if (dynamic_cast<const ast::UndefinedLit*>(&e)) return literal(Literal::Undefined);
        if (dynamic_cast<const ast::ThisExpr*>(&e)) return give(Do::Read, {scope_}, "this");
        if (const auto* n = dynamic_cast<const ast::Ident*>(&e)) {
            if (n->name.starts_with('#')) throw Unsupported{"`" + n->name + "`"};
            return give(Do::Read, {scope_}, n->name);
        }
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) {
            if (f->name.empty() || f->isArrow) return closure(*f, {});
            // 15.2.5: it has its name in a scope of its own.
            const Reg was = scope_;
            scope_ = record({f->name}, {true});
            const Reg made = closure(*f, f->name);
            initialize(f->name, made);
            scope_ = was;
            return made;
        }
        if (const auto* m = dynamic_cast<const ast::MemberAccess*>(&e)) {
            const Reference r = reference(*m);
            return read(r);
        }
        if (const auto* x = dynamic_cast<const ast::IndexAccess*>(&e)) return read(reference(*x));
        if (const auto* c = dynamic_cast<const ast::Call*>(&e)) return call(*c);
        if (const auto* n = dynamic_cast<const ast::NewExpr*>(&e)) {
            std::vector<Reg> in = {value(*n->callee)};
            std::string constructs = arguments(n->args, in, "construct");
            return perform(std::move(constructs), std::move(in));
        }
        if (const auto* u = dynamic_cast<const ast::Unary*>(&e)) return unary(*u);
        if (const auto* b = dynamic_cast<const ast::Binary*>(&e)) return binary(*b);
        if (const auto* t = dynamic_cast<const ast::Ternary*>(&e)) {
            const Reg out = reg();
            const At is = test(truth(*t->condition));
            Place on;
            moveTo(out, value(*t->thenExpr));
            go(on);
            otherwise(is);
            moveTo(out, value(*t->elseExpr));
            here(on);
            return out;
        }
        if (const auto* t = dynamic_cast<const ast::TemplateLit*>(&e)) {
            // 13.2.8.6: each substitution becomes a String as soon as it has a value.
            std::vector<Reg> parts;
            for (size_t i = 0; i < t->quasis.size(); ++i) {
                if (!t->quasis[i].empty()) parts.push_back(string(t->quasis[i]));
                if (i < t->exprs.size()) parts.push_back(perform("to string", {value(*t->exprs[i])}));
            }
            if (parts.empty()) return string({});
            return parts.size() == 1 ? parts[0] : perform("join", std::move(parts));
        }
        if (const auto* a = dynamic_cast<const ast::ArrayLit*>(&e)) {
            if (spreads(a->elements)) return listed(a->elements);
            std::vector<Reg> in;
            const bool whole = std::all_of(a->elements.begin(), a->elements.end(), [](const ast::ExprPtr& x) { return x != nullptr; });
            if (whole && a->elements.size() <= kMostAtOnce) {
                for (const ast::ExprPtr& x : a->elements) in.push_back(value(*x));
                return perform("array", std::move(in));
            }
            // Its length first, which no element's value can tell, and then each there is.
            const Reg made = perform("array of length", {literal(Literal::Number, {}, static_cast<double>(a->elements.size()))});
            for (size_t i = 0; i < a->elements.size(); ++i) {
                if (a->elements[i]) perform("define", {made, string(std::to_string(i)), value(*a->elements[i])});
            }
            return made;
        }
        if (const auto* o = dynamic_cast<const ast::ObjectLit*>(&e)) return object(*o);
        if (const auto* d = dynamic_cast<const ast::DestructuringAssign*>(&e)) {
            const Reg v = value(*d->value);
            pattern(*d->pattern, v, Into::Assigned);
            return v;
        }
        if (const auto* r = dynamic_cast<const ast::RegExpLit*>(&e)) return perform("regular expression", {string(r->pattern), string(r->flags)});
        if (const auto* c = dynamic_cast<const ast::ClassExpr*>(&e)) return defined(*c, c->name);
        if (dynamic_cast<const ast::SuperMember*>(&e)) return read(reference(e));
        if (const auto* s = dynamic_cast<const ast::SuperCall*>(&e)) return superCall(*s);
        if (const auto* t = dynamic_cast<const ast::TaggedTemplate*>(&e)) return tagged(*t);
        if (dynamic_cast<const ast::NewTargetExpr*>(&e)) return give(Do::Read, {scope_}, "new.target");
        if (const auto* y = dynamic_cast<const ast::YieldExpr*>(&e)) return suspension(*y);
        throw Unsupported{"an expression of another kind"};
    }

    Reg object(const ast::ObjectLit& o) {
        if (o.isModuleNamespace) throw Unsupported{"the object of a module"};
        // Its methods find it, where `super` starts from, in a scope around it.
        const Reg was = scope_;
        if (!o.homeName.empty()) scope_ = record({o.homeName}, {true});
        const Reg made = objectIn(o);
        scope_ = was;
        return made;
    }
    Reg objectIn(const ast::ObjectLit& o) {
        const auto method = [&](const ast::ObjectProp& p, const std::string& name) {
            return closure(dynamic_cast<const ast::FunctionExpr&>(*p.value), name);
        };
        const bool plain = o.homeName.empty() && std::all_of(o.props.begin(), o.props.end(), [](const ast::ObjectProp& p) {
            return !p.computed() && p.accessor == ast::AccessorKind::None && !p.coverInitialized && !dynamic_cast<const ast::SpreadElement*>(p.value.get()) &&
                   (p.key != "__proto__" || p.isMethod || p.shorthand);
        });
        if (plain) {
            // The values, and then the object: no value can tell, as it has no name yet.
            std::string what = "object";
            std::vector<Reg> in;
            std::set<std::string> keys;
            bool atOnce = o.props.size() <= kMostAtOnce;
            for (const ast::ObjectProp& p : o.props) {
                what += " " + std::to_string(p.key.size()) + ":" + p.key;
                in.push_back(p.isMethod ? method(p, p.key) : named(*p.value, p.key));
                atOnce = keys.insert(p.key).second && !isIndex(p.key) && p.key != "__proto__" && atOnce;
            }
            if (atOnce) return perform(std::move(what), std::move(in));
            const Reg made = perform("object", {});
            for (size_t i = 0; i < in.size(); ++i) perform("define", {made, string(o.props[i].key), in[i]});
            return made;
        }
        const Reg made = perform("object", {});
        if (!o.homeName.empty()) initialize(o.homeName, made);
        for (const ast::ObjectProp& p : o.props) {
            if (p.coverInitialized) throw Unsupported{"a pattern"};
            if (const auto* spread = dynamic_cast<const ast::SpreadElement*>(p.value.get())) {
                perform("copy properties", {made, value(*spread->argument)});
                continue;
            }
            // A key written as a string is known here, and with it the function's name.
            const auto* text = dynamic_cast<const ast::StringLit*>(p.keyExpr.get());
            const bool isKnown = !p.computed() || text;
            const std::string name = text ? text->value : p.key;
            if (p.accessor != ast::AccessorKind::None) {
                const bool gets = p.accessor == ast::AccessorKind::Getter;
                const Reg key = p.computed() ? value(*p.keyExpr) : string(name);
                const Reg fn = method(p, isKnown ? (gets ? "get " : "set ") + name : kUnnamed);
                const Reg none = literal(Literal::Undefined);
                perform("define accessor enumerable", {made, key, gets ? fn : none, gets ? none : fn});
                continue;
            }
            if (!p.computed() && !p.shorthand && !p.isMethod && name == "__proto__") {
                perform("set prototype", {made, value(*p.value)});
                continue;
            }
            if (isKnown) {
                const Reg key = string(name);
                perform("define", {made, key, p.isMethod ? method(p, name) : named(*p.value, name)});
                continue;
            }
            const Reg key = perform("to property key", {made, value(*p.keyExpr)});
            const auto* fn = dynamic_cast<const ast::FunctionExpr*>(p.value.get());
            const Reg v = p.isMethod ? method(p, fn->name) : namedBy(*p.value, key);
            if (p.isMethod) perform("name function", {v, key});
            perform("define", {made, key, v});
        }
        return made;
    }

    static bool spreads(const std::vector<ast::ExprPtr>& list) {
        return std::any_of(list.begin(), list.end(), [](const ast::ExprPtr& x) { return dynamic_cast<const ast::SpreadElement*>(x.get()) != nullptr; });
    }
    // The values of a list with a spread in it, as an array of them (13.2.4.1, 13.3.8.1).
    Reg listed(const std::vector<ast::ExprPtr>& list) {
        const Reg all = perform("array", {});
        for (const ast::ExprPtr& x : list) {
            if (!x) {
                const Reg length = string("length");
                const Reg was = perform("to number", {perform("get", {all, length})});
                perform("set strict", {all, length, perform("+", {was, literal(Literal::Number, {}, 1)})});
            } else if (const auto* spread = dynamic_cast<const ast::SpreadElement*>(x.get())) {
                perform("append each", {all, value(*spread->argument)});
            } else {
                perform("append", {all, value(*x)});
            }
        }
        return all;
    }

    static bool isProperty(const ast::Expr& e) {
        return dynamic_cast<const ast::MemberAccess*>(&e) || dynamic_cast<const ast::IndexAccess*>(&e) || dynamic_cast<const ast::SuperMember*>(&e);
    }
    Reference reference(const ast::Expr& e) override {
        if (const auto* m = dynamic_cast<const ast::MemberAccess*>(&e)) {
            const Reg base = link(*m->object);
            if (m->optional) unlessNullish(base);
            if (m->isPrivate) return {base, kNone, kNone, m->property};
            return {base, string(m->property), kNone, {}};
        }
        if (const auto* s = dynamic_cast<const ast::SuperMember*>(&e)) {
            // 13.3.7.1: `this`, the key, and where the search starts only then.
            const Reg self = give(Do::Read, {scope_}, "this");
            const Reg key = s->propertyExpr ? value(*s->propertyExpr) : string(s->property);
            return {perform("prototype of home", {hidden(s->homeBinding)}), key, self, {}};
        }
        const auto& x = dynamic_cast<const ast::IndexAccess&>(e);
        const Reg base = link(*x.object);
        if (x.optional) unlessNullish(base);
        return {base, value(*x.index), kNone, {}};
    }
    // 13.3.7.1 SuperCall. The object is bound and only then gets its elements.
    Reg superCall(const ast::SuperCall& c) {
        if (source_.constructs != Source::OfDerived) throw Unsupported{"`super()` in an arrow"};
        std::vector<Reg> in = {perform("super constructor", {hidden(c.homeBinding)})};
        std::string calls = arguments(c.args, in, "super call");
        const Reg made = perform(std::move(calls), std::move(in));
        give2Text(Do::Bind, {scope_, made}, "this");
        instanceElements(made);
        return made;
    }

    // 13.3.9: a nullish value before a `?.` ends the whole chain it is in, with
    // nothing after it evaluated. Parentheses end a chain.
    Reg chained(Literal otherwiseIs, const std::function<Reg()>& chain) {
        const Reg out = reg();
        Place ended, on;
        Place* const around = std::exchange(chainEnds_, &ended);
        moveTo(out, chain());
        chainEnds_ = around;
        go(on);
        here(ended);
        moveTo(out, literal(otherwiseIs));
        here(on);
        return out;
    }
    Reg link(const ast::Expr& e) {
        inChain_ = !e.parenthesized;
        const Reg r = value(e);
        inChain_ = false;
        return r;
    }
    void unlessNullish(Reg v) {
        const At is = test(give(Do::IsNullish, {v}));
        go(*chainEnds_);
        otherwise(is);
    }
    Reg read(const Reference& r) {
        if (!r.privateName.empty()) return readPrivate(r.privateName, r.base);
        if (r.receiver != kNone) return perform("super get", {r.base, r.key, r.receiver});
        return perform("get", {r.base, r.key});
    }
    void write(const Reference& r, Reg v) override {
        if (!r.privateName.empty()) writePrivate(r.privateName, r.base, v);
        else if (r.receiver != kNone) perform(strict_ ? "super set strict" : "super set", {r.base, r.key, r.receiver, v});
        else perform(strict_ ? "set strict" : "set", {r.base, r.key, v});
    }

    // Adds the arguments to `in`. Where one is a spread it is one array of them
    // all that is added, and the operation, whose name this gives, takes that.
    std::string arguments(const std::vector<ast::ExprPtr>& args, std::vector<Reg>& in, const std::string& operation) {
        if (spreads(args)) {
            in.push_back(listed(args));
            return operation + " with each";
        }
        for (const ast::ExprPtr& a : args) in.push_back(value(*a));
        return operation;
    }
    // Whether the name is the global here. Not translated if some scope of the program has it.
    bool isGlobal(const std::string& name) override {
        if (source_.bound && source_.bound->contains(name)) throw Unsupported{"`" + name + "` where the program binds the name too"};
        return true;
    }
    // What a call calls, and on what (13.3.6.1).
    std::vector<Reg> called(const ast::Expr& e, bool endsChain) {
        if (endsChain && ast::containsOptionalLink(e)) {
            // `(a?.b)()`: the chain ends in the parentheses, and `a` is still what `b` is called on.
            const Reg on = reg();
            moveTo(on, literal(Literal::Undefined));
            const Reg callee = chained(Literal::Undefined, [&] {
                if (!isProperty(e)) {
                    inChain_ = true;
                    return valueOf(e);
                }
                const Reference r = reference(e);
                const Reg found = read(r);
                moveTo(on, r.receiver != kNone ? r.receiver : r.base);
                return found;
            });
            return {callee, on};
        }
        if (isProperty(e)) {
            const Reference r = reference(e);
            const Reg found = read(r);
            return {found, r.receiver != kNone ? r.receiver : r.base};
        }
        const Reg callee = link(e);
        return {callee, literal(Literal::Undefined)};
    }
    // 13.3.11.1. Each place in the source has one template object (13.2.8.4), so it is the place's name.
    Reg tagged(const ast::TaggedTemplate& t) {
        const ast::TemplateLit& l = *t.templateLit;
        std::vector<Reg> in = called(*t.tag, true);
        std::string content;
        for (size_t i = 0; i < l.quasis.size(); ++i) {
            const bool isCooked = std::find(l.uncooked.begin(), l.uncooked.end(), i) == l.uncooked.end();
            content += pieceOfTemplate(isCooked ? &l.quasis[i] : nullptr);
        }
        content += "raw ";
        for (const std::string& raw : l.rawQuasis) content += pieceOfTemplate(&raw);
        in.push_back(give(Do::Template, {}, placeOfTemplate(t.span) + content));
        for (const ast::ExprPtr& x : l.exprs) in.push_back(value(*x));
        return perform("call", std::move(in));
    }
    Reg call(const ast::Call& c) {
        if (c.evalSite || c.isObjectRest) throw Unsupported{"a call of another kind"};
        std::vector<Reg> in;
        if (const auto* m = dynamic_cast<const ast::MemberAccess*>(c.callee.get()); m && !m->isPrivate) {
            const auto* of = dynamic_cast<const ast::Ident*>(m->object.get());
            if (of && of->name == "console" && ast::consoleStreamOf("console." + m->property) != ast::ConsoleStream::None && isGlobal("console") && source_.consoleKept) {
                const auto to = ast::consoleStreamOf("console." + m->property);
                if (c.optional || m->optional) throw Unsupported{"an optional call of the console's"};
                std::string prints = arguments(c.args, in, to == ast::ConsoleStream::Err ? "print error" : "print");
                perform(std::move(prints), std::move(in));
                return literal(Literal::Undefined);
            }
            if (of && of->name == "Object" && !c.optional && !m->optional) {
                if (const auto all = definitions(c, m->property); all && isGlobal("Object")) {
                    const Reg to = value(*c.args[0]);
                    std::vector<Reg> values;
                    for (const Definition& d : *all) values.push_back(d.value ? named(*d.value, "value") : literal(Literal::Undefined));
                    for (size_t i = 0; i < all->size(); ++i) perform((*all)[i].operation, {to, string((*all)[i].key), values[i]});
                    return to;
                }
            }
            if (of && of->name == "Math" && source_.mathKept && (m->property == "min" || m->property == "max") &&
                c.args.size() > 2 && c.args.size() <= 8 && !spreads(c.args) && !c.optional && !m->optional && isGlobal("Math")) {
                const Reference r = reference(*m);
                const Reg fn = read(r);
                arguments(c.args, in, "call");
                Reg most = in[0];
                for (size_t i = 1; i < in.size(); ++i) most = perform("call", {fn, r.base, most, in[i]});
                return most;
            }
        }
        in = called(*c.callee, c.callee->parenthesized);
        if (c.optional) unlessNullish(in[0]);
        std::string calls = arguments(c.args, in, "call");
        return perform(std::move(calls), std::move(in));
    }

    // 13.5.1.2
    Reg deleted(const ast::Expr& e) {
        if (dynamic_cast<const ast::SuperMember*>(&e)) throw Unsupported{"`delete` of `super`'s"};
        if (isProperty(e)) {
            const auto removes = [&] {
                const Reference r = reference(e);
                return perform(strict_ ? "delete strict" : "delete", {r.base, r.key});
            };
            return ast::containsOptionalLink(e) ? chained(Literal::True, removes) : removes();
        }
        if (dynamic_cast<const ast::Ident*>(&e)) throw Unsupported{"`delete` of a name"};
        value(e);
        return literal(Literal::True);
    }

    Reg unary(const ast::Unary& u) {
        using enum ast::UnaryOp;
        switch (u.op) {
            case Not: return perform("not", {truth(*u.operand)});
            case Negate: return perform("negate", {value(*u.operand)});
            case Posate: return perform("to number", {value(*u.operand)});
            case BitNot: return perform("bitwise not", {value(*u.operand)});
            case TypeOf:
                // Of a name nothing binds it is "undefined" (13.5.3.1).
                if (const auto* n = dynamic_cast<const ast::Ident*>(u.operand.get())) {
                    const Reg r = value(*n);
                    if (out_.steps.back().what == Do::Read) out_.steps.back().ofTypeOf = true;
                    return perform("typeof", {r});
                }
                return perform("typeof", {value(*u.operand)});
            case Void: value(*u.operand); return literal(Literal::Undefined);
            case PreInc: case PreDec: case PostInc: case PostDec: {
                const bool up = u.op == PreInc || u.op == PostInc, before = u.op == PreInc || u.op == PreDec;
                const auto step = [&](Reg old) { return perform(up ? "step up" : "step down", {old}); };
                if (const auto* n = dynamic_cast<const ast::Ident*>(u.operand.get())) {
                    const Reg old = perform("to numeric", {give(Do::Read, {scope_}, n->name)});
                    const Reg now = step(old);
                    give2Text(Do::Write, {scope_, now}, n->name);
                    return before ? now : old;
                }
                if (!isProperty(*u.operand)) break;
                const Reference r = keyed(reference(*u.operand));
                const Reg old = perform("to numeric", {read(r)});
                const Reg now = step(old);
                write(r, now);
                return before ? now : old;
            }
            case Delete: return deleted(*u.operand);
        }
        throw Unsupported{std::string("`") + ast::unaryOpName(u.op) + "` of this"};
    }
    // A key used twice is made a property key once (13.15.2, 13.4).
    Reference keyed(Reference r) {
        if (!r.privateName.empty()) return r;
        r.key = perform("to property key", {r.base, r.key});
        return r;
    }

    Reg binary(const ast::Binary& b) {
        using enum ast::BinaryOp;
        const auto shorted = [&](ast::BinaryOp op, Reg left, const std::function<Reg()>& right) {
            const Reg out = reg();
            moveTo(out, left);
            const At is = test(op == NullishCoalescing || op == NullishAssign ? give(Do::IsNullish, {left}) : perform("to boolean", {left}));
            const bool onTrue = op != LogicalOr && op != LogicalOrAssign;
            Place on;
            if (!onTrue) {
                go(on);
                otherwise(is);
            }
            moveTo(out, right());
            go(on);
            if (onTrue) otherwise(is);
            else open_ = false;
            here(on);
            return out;
        };
        switch (b.op) {
            case Comma: value(*b.lhs); return value(*b.rhs);
            case LogicalAnd: case LogicalOr: case NullishCoalescing:
                return shorted(b.op, value(*b.lhs), [&] { return value(*b.rhs); });
            default: break;
        }
        if (!ast::isAssignOp(b.op)) {
            if (const auto* n = dynamic_cast<const ast::Ident*>(b.lhs.get()); n && n->name.starts_with('#')) {
                const Reg table = hidden(n->name);
                return perform("has private", {table, value(*b.rhs)});
            }
            const Reg left = value(*b.lhs);
            const Reg right = value(*b.rhs);
            return perform(ast::binaryOpName(b.op), {left, right});
        }
        // 13.15.2
        const bool simple = b.op == Assign, logical = b.op == LogicalAndAssign || b.op == LogicalOrAssign || b.op == NullishAssign;
        const auto combined = [&](Reg old) { return perform(ast::binaryOpName(ast::compoundAssignBase(b.op)), {old, value(*b.rhs)}); };
        if (const auto* n = dynamic_cast<const ast::Ident*>(b.lhs.get())) {
            const auto put = [&](Reg v) {
                give2Text(Do::Write, {scope_, v}, n->name);
                return v;
            };
            const auto right = [&] { return n->parenthesized ? value(*b.rhs) : named(*b.rhs, n->name); };
            if (simple) return put(right());
            const Reg old = give(Do::Read, {scope_}, n->name);
            return logical ? shorted(b.op, old, [&] { return put(right()); }) : put(combined(old));
        }
        if (!isProperty(*b.lhs)) throw Unsupported{"an assignment to this"};
        Reference r = reference(*b.lhs);
        const auto put = [&](Reg v) {
            write(r, v);
            return v;
        };
        if (simple) return put(value(*b.rhs));
        r = keyed(r);
        const Reg old = read(r);
        return logical ? shorted(b.op, old, [&] { return put(value(*b.rhs)); }) : put(combined(old));
    }

    const Source& source_;
    Place* chainEnds_ = nullptr;  // where a `?.` goes with nothing before it
    bool inChain_ = false;        // the next expression is a link of the chain around it
};

}  // namespace

// Whether evaluating it is seen by nothing.
static bool doesNothing(const ast::Expr& e) {
    if (const auto* a = dynamic_cast<const ast::ArrayLit*>(&e)) return a->elements.empty();
    if (const auto* o = dynamic_cast<const ast::ObjectLit*>(&e)) return o->props.empty();
    return dynamic_cast<const ast::NumberLit*>(&e) || dynamic_cast<const ast::StringLit*>(&e) || dynamic_cast<const ast::BoolLit*>(&e) ||
           dynamic_cast<const ast::NullLit*>(&e) || dynamic_cast<const ast::UndefinedLit*>(&e) || dynamic_cast<const ast::FunctionExpr*>(&e);
}

bool readsAtOnce(const ast::BindingPattern& p, bool assigned) {
    return !p.elements.empty() && p.elements.size() <= 8 && std::all_of(p.elements.begin(), p.elements.end(), [&](const ast::PatternElement& e) {
        if (e.isRest || e.target) return false;
        if (assigned && (e.pattern || e.defaultValue || e.name.empty())) return false;
        return !e.defaultValue || doesNothing(*e.defaultValue);
    });
}

bool stepsOf(const Source& source, Steps& out, std::string& unsupported) {
    try {
        Translation(source, out).run();
        return true;
    } catch (const Unsupported& u) {
        unsupported = u.what;
        return false;
    }
}

}  // namespace bronze::check::js_steps
