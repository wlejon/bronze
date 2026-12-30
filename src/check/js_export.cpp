#include "check/js_export.h"

#include "ast/queries.h"
#include "check/js_comparison.h"
#include "check/js_export_compiled.h"
#include "check/js_later.h"
#include "check/js_loops_back.h"
#include "check/js_private_names.h"
#include "check/js_steps_descriptors.h"
#include "ast/assigned.h"
#include "check/prove_js_il_find.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "parse/with_scope.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace bronze::check {

namespace {

using js_export::asksForFirst;
using js_export::bits;
using js_export::classExtends;
using js_export::compiled;
using js_export::isNamedByKey;
using js_export::isUnnamed;
using js_export::NotWritten;
using js_export::slotsOfModule;
using js_export::startedBy;
using js_export::text;

class Source {
public:
    // The binding `this` is read from in a compiled function: an arrow has it from around it.
    static constexpr const char* kThis = "%this";
    struct Made {
        uint32_t function;
        bool usesThis;  // an arrow, that uses the `this` around it
        bool usesOwn;   // it uses the name it has in itself
    };
    // The places of tagged templates in the source, and the number that compiled code has each by.
    using Templates = std::map<std::string, int32_t>;
    void templates(const Templates* all) { templates_ = all; }
    using Which = std::function<Made(const ast::Node*, const std::string&)>;
    // `consoleKept`: `console` is what it is at the start, and no name of the program's.
    // `bound`: what any scope of the program binds; `around`: what those around the function do, of what is in it.
    Source(bool consoleKept, const std::set<std::string>& bound, std::set<std::string> around, std::optional<size_t> givenCount = std::nullopt)
        : consoleKept_(consoleKept), bound_(bound), around_(std::move(around)), givenCount_(givenCount) {}
    // `which`: the number of the compiled function that one made in it is, told its node and the name it has in itself.
    // (<mode> <`this`, `none`, or `derived` of the constructor of a class that extends another> (<parameter> ...) <the rest parameter>
    // (<statement> ...) (<what an object gets of the class whose constructor it is, before anything else> ...))
    std::string function(const js_il_detail::JsFunction& js, bool strict, bool isArrow, Which which) {
        which_ = std::move(which);
        isArrow_ = isArrow;
        inAsync_ = js.isAsync;
        return functionWith(*js.params, *js.body, strict, "(");
    }
    // The elements of the classes that the function, or the class it constructs, is written in, the innermost last.
    void within(std::vector<const std::vector<ast::ClassMethod>*> classes) { in_ = std::move(classes); }
    // A `super()` of the constructor may run after another.
    void superAsks() { superAsks_ = true; }
    // And one is in an arrow: if it is this one, then of the class with these elements.
    void superInArrow(const std::vector<ast::ClassMethod>* ofArrow = nullptr) {
        superAsks_ = thisAsks_ = true;
        constructs_ = ofArrow;
    }
    // The function is given its `arguments`, which may be used by an arrow in it alone.
    void takesArguments() { usesArguments_ = true; }
    // Of the function that was written last: whether it is given a `this`.
    bool givenThis() const { return usesThis_ && !isArrow_; }
    bool givenArguments() const { return usesArguments_ && !isArrow_; }
    std::string constructor(const std::vector<ast::ClassMethod>& elements, bool extends, Which which) {
        which_ = std::move(which);
        strict_ = true;
        in_.push_back(&elements);
        if (extends) constructs_ = &elements;
        if (js_compare::constructorHides(elements, extends)) throw NotWritten{js_compare::kHides};
        const std::string first = "(" + (extends ? "" : added(elements, false));
        for (const ast::ClassMethod& m : elements) {
            if (m.isConstructor) return functionWith(m.fn->params, m.fn->body, true, first);
        }
        throw NotWritten{"a class without a constructor"};
    }

    // A whole script, `(<definition> ...) (<statement> ...)`: each function in it is
    // in a list by itself, and is told by its place there where it is made.
    std::string script(const ast::Module& m) {
        std::vector<std::string> functions;
        functions_ = &functions;
        strict_ = m.strict;
        const std::string body = list(m.body, true);
        std::string out = "(";
        for (const std::string& f : functions) out += "\n " + f;
        return out + ")\n " + body;
    }

private:
    std::string functionWith(const std::vector<ast::Param>& params, const std::vector<ast::StmtPtr>& body, bool strict, const std::string& first) {
        strict_ = functionStrict_ = strict;
        rebound_ = ast::getDeeplyReboundNames(body);
        const std::string in = parameters(params);
        const std::string its = list(body, true);
        const std::string out = std::string(strict ? "(strict " : "(sloppy ") + (constructs_ && !isArrow_ ? "derived " :usesThis_ && !isArrow_ ? "this " : "none ") + in + " " + its + " " + first +
                                ((givesNewTarget_ || superAsks_) && !isArrow_ ? "(bind-new-target) " : "") + (superAsks_ && !isArrow_ ? "(bind-allocated) " : "") + (thisAsks_ && !isArrow_ ? "(bind-flagged) " : "") + "))";
        if (!usesArguments_ || isArrow_) return out;
        // (with-arguments <how many of them it is given in parameters, if it may be given how many there are instead of them, else `list`> <function>)
        return "(with-arguments " + (givenCount_ ? std::to_string(*givenCount_) : "list") + " " + out + ")";
    }
    // (<parameter> ...) <the rest parameter>, where a parameter is `<name>`, or (param <target> <default>).
    std::string parameters(const std::vector<ast::Param>& params) {
        std::string in = "(", rest = "none";
        for (const ast::Param& p : params) {
            if (p.isRest) rest = p.pattern ? pattern(*p.pattern) : text(p.name);
            else if (!p.pattern && !p.defaultValue) in += text(p.name) + " ";
            else in += "(param " + (p.pattern ? pattern(*p.pattern) : "(name " + text(p.name) + ")") + " " + defaultOf(p.defaultValue, p.pattern ? "" : p.name) + ") ";
        }
        return in + ") " + rest;
    }

    // (define <mode> <kind> <plain, generator, async or async-generator> <name> <whether it has its name in a scope of its own>
    // (<parameter> ...) <the rest parameter> <whether it uses `arguments`> (<statement> ...))
    // and, where it is made, (function <which>).
    std::string made(const std::vector<ast::Param>& params, const std::vector<ast::StmtPtr>& body, bool strict, const char* kind, const std::string& called,
                     bool named, bool isAsync, bool isGenerator) {
        if (!functions_) throw NotWritten{"a function in it"};
        const char* suspends = isAsync ? (isGenerator ? "async-generator " : "async ") : isGenerator ? "generator " : "plain ";
        const Asynchronous around(inAsync_, isAsync);
        return defined(strict, kind, called, named, suspends, [&] {
            const std::string in = parameters(params);
            return std::pair{in, list(body, true)};
        });
    }
    // Whether a `yield` is one of an async generator's, for as long as this is.
    struct Asynchronous {
        Asynchronous(bool& at, bool is) : at_(at), was_(std::exchange(at, is)) {}
        ~Asynchronous() { at_ = was_; }
        Asynchronous(const Asynchronous&) = delete;
        Asynchronous& operator=(const Asynchronous&) = delete;
        bool& at_;
        bool was_;
    };

    // `write` gives the parameters and the body.
    std::string defined(bool strict, const char* kind, const std::string& called, bool named, const char* suspends,
                        const std::function<std::pair<std::string, std::string>()>& write) {
        const size_t at = functions_->size();
        functions_->emplace_back();
        const bool isArrow = kind == std::string("arrow");
        const bool wasStrict = std::exchange(strict_, strict), used = std::exchange(usesArguments_, false);
        const auto [in, its] = write();
        const bool uses = usesArguments_;
        // An arrow's `arguments` are those of the function around it.
        usesArguments_ = isArrow ? used || uses : used;
        strict_ = wasStrict;
        (*functions_)[at] = std::string(strict ? "(define strict " : "(define sloppy ") + kind + " " + suspends + text(called) + (named ? " own " : " none ") + in +
                            (uses && !isArrow ? " arguments " : " none ") + its + ")";
        return "(function " + std::to_string(at) + ")";
    }
    // What fills in for undefined, or `none`.
    std::string defaultOf(const ast::ExprPtr& e, const std::string& by) { return !e ? "none" : by.empty() ? value(*e) : named(*e, by); }

    // (object-pattern (element <key> <target> <default>) ... ) and (array-pattern ...),
    // whose elements have no key; a rest is (rest <target>), a hole `none`. A key is
    // (string <text>) or (computed <expression>).
    // Of a compiled function an array's is (array-record <`once` if it reads a dense array's elements at once, else `steps`> ...), which
    // goes through an iterator that knows whether it is done. `assigned`: its names are whatever they find.
    std::string pattern(const ast::BindingPattern& p, bool assigned = false) {
        std::string out = p.isObject ? "(object-pattern" : functions_ ? "(array-pattern" : js_steps::readsAtOnce(p, assigned) ? "(array-record once" : "(array-record steps";
        for (const ast::PatternElement& e : p.elements) {
            if (!e.pattern && !e.target && e.name.empty()) {
                out += " none";
                continue;
            }
            const auto key = [&] { return e.keyExpr ? "(computed " + value(*e.keyExpr) + ") " : "(string " + text(e.key) + ") "; };
            const std::string its = e.isRest ? "(rest " : p.isObject ? "(element " + key() : "(element ";
            const auto* into = dynamic_cast<const ast::Ident*>(e.target.get());
            if (assigned && !e.pattern) assignsAsItsFunction(into ? into->name : e.name);
            const std::string to = e.pattern ? pattern(*e.pattern, assigned) : e.target ? value(*e.target) : "(name " + name(e.name) + ")";
            out += " " + its + to + (e.isRest ? "" : " " + defaultOf(e.defaultValue, e.pattern || e.target ? "" : e.name)) + ")";
        }
        return out + ")";
    }

    // `this` in a compiled function
    std::string self() const { return thisAsks_ ? "(this-flagged)" : "(name " + text(kThis) + ")"; }

    // What `to`, the object `new` makes or the class itself, gets of a class (7.3.34), an expression for each:
    // (define-on <key> <value>), (private-on <name> <value>) or (call-on <function> <object>).
    std::string added(const std::vector<ast::ClassMethod>& elements, bool ofClass) {
        const std::string self = "(name " + text(kThis) + ")";
        const bool wasInField = std::exchange(inField_, true);
        std::string out;
        for (const js_private::Name& p : js_private::namesOf(elements)) {
            if (p.kind == js_private::Name::Field || p.isStatic != ofClass) continue;
            const auto on = [&](const std::string& name, bool has, const std::string& function) {
                out += "(private-on " + text(name) + " " + (has ? "(name " + text(function) + ")" : "undefined") + ") ";
            };
            const bool isAccessor = p.kind == js_private::Name::Accessor;
            on(p.name, !isAccessor || p.getter, js_private::functionOf(p.name));
            if (isAccessor) on(js_private::setterOf(p.name), p.setter, js_private::setterFunctionOf(p.name));
        }
        for (size_t at = 0; at < elements.size(); ++at) {
            const ast::ClassMethod& m = elements[at];
            if (m.isStatic != ofClass) continue;
            if (m.isStaticBlock) out += "(call-on " + made(*m.fn, "") + " " + self + ") ";
            if (!m.isField) continue;
            const auto* written = dynamic_cast<const ast::StringLit*>(m.keyExpr.get());
            const bool names = m.init && m.keyExpr && !written && isNamedByKey(*m.init);
            const std::string v = m.init ? value(*m.init) : "undefined", define = names ? "(define-on-named " : "(define-on ";
            if (m.isPrivate()) out += "(private-on " + text(m.name) + " " + v + ") ";
            else if (const std::string key = keyOf(elements, at); !key.empty()) out += define + "(name " + text(key) + ") " + v + ") ";
            else out += define + (m.keyExpr ? value(*m.keyExpr) : "(string " + text(m.name) + ")") + " " + v + ") ";
        }
        inField_ = wasInField;
        return out;
    }
    // The bindings a class has of its own, as js_steps_class.h names them.
    static std::string keyOf(const std::vector<ast::ClassMethod>& elements, size_t at) {
        const ast::ClassMethod& m = elements[at];
        if (!m.isField || m.isPrivate() || !m.keyExpr) return {};
        if (dynamic_cast<const ast::StringLit*>(m.keyExpr.get()) || dynamic_cast<const ast::NumberLit*>(m.keyExpr.get())) return {};
        return std::to_string(at) + "\x01key";
    }

    // A class of a compiled function:
    // (class-made <name> <heritage> <suffix of its home bindings> <constructor> (<private name> ...) (<element> ...) (<what the class itself gets> ...))
    // An element is (key <binding> <expression>), (function-of <binding> <function>), or
    // (<`method`, `get` or `set`> <`static` or `instance`> <(string <text>) or (computed <expression>)> <function>).
    std::string classMade(const ast::Node& cls, const std::string& name, const ast::Expr* superClass, const std::string& superName, const std::string& homeSuffix,
                          const std::vector<ast::ClassMethod>& elements) {
        const bool wasStrict = std::exchange(strict_, true);
        const std::string base = superClass ? value(*superClass) : superName.empty() ? "none" : "(name " + text(superName) + ")";
        const std::string ctor = "(function " + std::to_string(which_(&cls, {}).function) + ")";
        std::string tables, all;
        for (const js_private::Name& p : js_private::namesOf(elements)) {
            tables += text(p.name) + " ";
            if (p.kind == js_private::Name::Accessor) tables += text(js_private::setterOf(p.name)) + " ";
        }
        in_.push_back(&elements);
        for (size_t at = 0; at < elements.size(); ++at) {
            const ast::ClassMethod& m = elements[at];
            if (const std::string key = keyOf(elements, at); !key.empty()) all += "(key " + text(key) + " " + value(*m.keyExpr) + ") ";
            if (m.isConstructor || m.isField || m.isStaticBlock) continue;
            if (m.isPrivate()) {
                all += "(function-of " + text(js_private::functionOf(m)) + " " + made(*m.fn, {}) + ") ";
                continue;
            }
            const auto* written = dynamic_cast<const ast::StringLit*>(m.keyExpr.get());
            const char* how = m.accessor == ast::AccessorKind::None ? "(method " : m.accessor == ast::AccessorKind::Getter ? "(get " : "(set ";
            const std::string key = m.keyExpr && !written ? "(computed " + value(*m.keyExpr) + ") " : "(string " + text(written ? written->value : m.name) + ") ";
            all += how + std::string(m.isStatic ? "static " : "instance ") + key + made(*m.fn, {}) + ") ";
        }
        // `this` in there is the class.
        const bool used = usesThis_;
        const std::string its = added(elements, true);
        in_.pop_back();
        usesThis_ = used;
        strict_ = wasStrict;
        return "(class-made " + (name.empty() ? "none" : text(name)) + " " + base + " " + text(homeSuffix) + " " + ctor + " (" + tables + ") (" + all + ") (" + its + "))";
    }

    // (class <name> <heritage> <suffix of its home bindings> <constructor> <elements of an
    // instance> <static elements> (<element> ...)): the two in the middle are functions
    // that are called on what gets the elements, or `none`.
    std::string classOf(const ast::Node& cls, const std::string& name, const ast::Expr* superClass, const std::string& superName, const std::string& homeSuffix,
                        const std::vector<ast::ClassMethod>& elements, const std::string& shown) {
        if (!functions_) return classMade(cls, name, superClass, superName, homeSuffix, elements);
        const bool wasStrict = std::exchange(strict_, true);
        const std::string base = superClass ? value(*superClass) : superName.empty() ? "none" : "(name " + text(superName) + ")";
        std::string ctor, its, ofClass, all;
        std::set<std::string> privates;
        const auto isText = [](const ast::ClassMethod& m) { return dynamic_cast<const ast::StringLit*>(m.keyExpr.get()); };
        const auto keyName = [&](size_t at) { return "%key" + std::to_string(at) + homeSuffix; };
        for (size_t at = 0; at < elements.size(); ++at) {
            const ast::ClassMethod& m = elements[at];
            if (m.isConstructor) {
                // The parser wrote the call in one that the source has not, and all of it has the class's place.
                const auto* only = m.fn->body.size() == 1 ? dynamic_cast<const ast::ExprStmt*>(m.fn->body[0].get()) : nullptr;
                const auto* call = only ? dynamic_cast<const ast::SuperCall*>(only->expr.get()) : nullptr;
                const bool isDefault = call && call->span.begin == m.fn->span.begin && call->span.end == m.fn->span.end;
                // One that is not written hands on what it is given, with no iterator of an array's (15.7.14).
                if (isDefault && base != "none") {
                    ctor = defined(true, "derived", shown, false, "plain ", [&] {
                        return std::pair{"() " + text("%args"), "((expr (super-all " + text(ast::kClassCtorBinding + homeSuffix) + ")))"};
                    });
                } else {
                    ctor = made(m.fn->params, m.fn->body, true, base == "none" ? "class" : "derived", shown, false, false, false);
                }
                continue;
            }
            if (m.isPrivate() && privates.insert(m.name).second) all += "(private-name " + text(m.name) + ") ";
            if (m.isStaticBlock) continue;
            if (m.isField) {
                if (m.keyExpr && !isText(m)) all += "(field-key " + text(keyName(at)) + " " + value(*m.keyExpr) + ") ";
                continue;
            }
            const char* how = m.accessor == ast::AccessorKind::None ? "method " : m.accessor == ast::AccessorKind::Getter ? "get " : "set ";
            const std::string pre = m.accessor == ast::AccessorKind::None ? "" : how;
            const std::string where = m.isStatic ? "static " : "instance ";
            if (m.isPrivate()) all += "(private " + where + how + text(m.name) + " " + made(*m.fn, pre + m.name) + ") ";
            else if (m.keyExpr && !isText(m)) all += "(" + std::string(how) + where + "computed " + value(*m.keyExpr) + " " + made(*m.fn, pre) + ") ";
            else {
                const std::string key = isText(m) ? isText(m)->value : m.name;
                all += "(" + std::string(how) + where + "(string " + text(key) + ") " + made(*m.fn, pre + key) + ") ";
            }
        }
        for (const bool isStatic : {false, true}) {
            bool any = false;
            for (const ast::ClassMethod& m : elements) any = any || (m.isStatic == isStatic && !m.isConstructor && (m.isField || m.isPrivate() || m.isStaticBlock));
            std::string& to = isStatic ? ofClass : its;
            to = !any ? "none" : defined(true, "method", "", false, "plain ", [&] {
                std::string body = "(";
                // The private methods come before any field (7.3.34); the class has their functions in bindings of its own.
                std::set<std::string> added;
                for (const ast::ClassMethod& m : elements) {
                    if (m.isStatic != isStatic || !m.isPrivate() || m.isField || !added.insert(m.name).second) continue;
                    const auto has = [&](ast::AccessorKind kind) {
                        return std::any_of(elements.begin(), elements.end(), [&](const ast::ClassMethod& o) { return o.name == m.name && o.accessor == kind; });
                    };
                    const auto kept = [&](ast::AccessorKind kind, const char* as) { return has(kind) ? "(name " + text(as + m.name) + ")" : std::string("undefined"); };
                    if (m.accessor == ast::AccessorKind::None) body += "(expr (add-private-method " + text(m.name) + " " + kept(ast::AccessorKind::None, "%method") + ")) ";
                    else body += "(expr (add-private-accessor " + text(m.name) + " " + kept(ast::AccessorKind::Getter, "%get") + " " + kept(ast::AccessorKind::Setter, "%set") + ")) ";
                }
                for (size_t at = 0; at < elements.size(); ++at) {
                    const ast::ClassMethod& m = elements[at];
                    if (m.isStatic != isStatic) continue;
                    if (m.isStaticBlock) body += "(expr (call-on " + made(*m.fn, "") + " (name " + text("this") + "))) ";
                    if (!m.isField) continue;
                    const bool kept = m.keyExpr && !isText(m);
                    const std::string key = isText(m) ? isText(m)->value : m.name;
                    const std::string v = !m.init ? "undefined" : kept ? named(*m.init, "") : named(*m.init, key);
                    if (m.isPrivate()) body += "(expr (add-private " + text(m.name) + " " + v + ")) ";
                    else if (kept) body += "(expr (define-field (name " + text(keyName(at)) + ") " + (m.init && isNamedByKey(*m.init) ? "named " : "as-is ") + v + ")) ";
                    else body += "(expr (define-field (string " + text(key) + ") as-is " + v + ")) ";
                }
                return std::pair{std::string("() none"), body + ")"};
            });
        }
        strict_ = wasStrict;
        return "(class " + (name.empty() ? "none" : text(name)) + " " + base + " " + text(homeSuffix) + " " + ctor + " " + its + " " + ofClass + " (" + all + "))";
    }
    std::string made(const ast::FunctionExpr& f, const std::string& called) {
        const bool own = f.kind == ast::FunctionKind::Normal && !f.name.empty();
        if (!functions_) return madeHere(&f, own ? f.name : std::string());
        const char* kind = f.isArrow ? "arrow" : f.kind == ast::FunctionKind::Normal ? "normal" : "method";
        return made(f.params, f.body, f.strict, kind, own ? f.name : called, own, f.isAsync, f.isGenerator);
    }
    std::string madeHere(const ast::Node* f, const std::string& own) {
        const Made m = which_(f, own);
        usesThis_ = usesThis_ || m.usesThis;
        const auto* arrow = dynamic_cast<const ast::FunctionExpr*>(f);
        const bool takesNewTarget = arrow && arrow->isArrow && ast::usesNewTarget(arrow->params, arrow->body);
        if (takesNewTarget && inField_) throw NotWritten{"`new.target` of an arrow in a field"};
        givesNewTarget_ = givesNewTarget_ || takesNewTarget;
        return "(function " + std::to_string(m.function) + (m.usesOwn ? " " + text(own) : "") + ")";
    }
    std::string declaredFunction(const ast::FunctionDecl& f) {
        return functions_ ? made(f.params, f.body, f.strict, "normal", f.name, false, f.isAsync, f.isGenerator) : madeHere(&f, {});
    }
    // A value something is named by, which gives a function without a name that (8.4.5).
    std::string named(const ast::Expr& e, const std::string& by) {
        if (!isUnnamed(e)) return value(e);
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) return made(*f, by);
        const auto& c = dynamic_cast<const ast::ClassExpr&>(e);
        return classOf(c, c.name, c.superClass.get(), c.superName, c.homeSuffix, c.methods, by);
    }

    // Of the functions with one name that a scope declares, all but the last, which are never made (10.2.11, 14.2.3 with B.3.2.5).
    static std::set<const ast::FunctionDecl*> replacedIn(const std::vector<const std::vector<ast::StmtPtr>*>& bodies) {
        std::map<std::string, const ast::FunctionDecl*> last;
        std::set<const ast::FunctionDecl*> out;
        for (const auto* body : bodies) {
            for (const ast::StmtPtr& s : *body) {
                const auto* f = dynamic_cast<const ast::FunctionDecl*>(s.get());
                if (!f) continue;
                if (const auto [at, isNew] = last.try_emplace(f->name, f); !isNew) out.insert(std::exchange(at->second, f));
            }
        }
        return out;
    }

    // `isBody`: of a function or a script. There a function declared is a `var`,
    // made before anything else; in a block it is a `let` that is.
    // `makes`: its functions are made in it, and not by what it is in.
    std::string list(const std::vector<ast::StmtPtr>& body, bool isBody = false, bool makesThem = true) {
        std::string first, out;
        const std::set<const ast::FunctionDecl*> replaced = replacedIn({&body});
        const std::set<std::string> around = classes_;
        for (const ast::StmtPtr& s : body) {
            const auto* c = dynamic_cast<const ast::ClassDecl*>(s.get());
            if (c && !functions_ && !rebound_.contains(c->name)) classes_.insert(c->name);
        }
        // Of a compiled function, those are made when something can first have them (js_later.h).
        const auto later = functions_ || !makesThem ? decltype(reachedFirstBy(body)){} : reachedFirstBy(body);
        std::set<const ast::FunctionDecl*> waiting;
        for (const auto& [_, fs] : later) waiting.insert(fs.begin(), fs.end());
        const auto makes = [&](const ast::FunctionDecl& f, const std::string& fn) {
            const std::string x = name(f.name);
            return isBody ? "(expr (binary = (name " + x + ") " + fn + ")) " : "(let " + x + " " + fn + ") ";
        };
        for (const ast::StmtPtr& s : body) {
            const auto* f = dynamic_cast<const ast::FunctionDecl*>(s.get());
            if (const auto at = later.find(s.get()); at != later.end()) {
                for (const ast::FunctionDecl* g : at->second) {
                    if (!replaced.contains(g)) out += makes(*g, madeHere(g, {}));
                }
            }
            if (!f) {
                if (const auto* c = dynamic_cast<const ast::ClassDecl*>(s.get())) {
                    out += (classes_.contains(c->name) ? "(let-class " : "(let ") + text(c->name) + " " + classOf(*c, c->name, c->superClass.get(), c->superName, c->homeSuffix, c->methods, c->name) + ") ";
                } else if (s) {
                    out += statement(*s) + " ";
                }
                continue;
            }
            // The `var` that code which is not strict has too is in the source here (parse/block_functions.h).
            if (!makesThem || replaced.contains(f)) continue;
            const std::string fn = declaredFunction(*f);
            if (isBody) first += "(var " + name(f->name) + " none) ";
            if (!waiting.contains(f)) first += makes(*f, fn);
        }
        classes_ = around;
        return "(" + first + disposes(body) + out + ")";
    }
    // Before the statements of a list that declares by `using`, after the functions that it declares: `(disposes <how>)`.
    std::string disposes(const std::vector<ast::StmtPtr>& body) const {
        bool any = false, waits = false;
        for (const ast::StmtPtr& s : body) {
            const auto* v = dynamic_cast<const ast::VarDecl*>(s.get());
            any = any || (v && (v->isUsing || v->isAwaitUsing));
            waits = waits || (v && v->isAwaitUsing);
        }
        return !any ? "" : !waits ? "(disposes sync) " : functions_ ? "(disposes async) " : "(disposes async-made) ";
    }
    // What a loop's head declares by `using` is disposed of after the loop (14.7.4.2), of which the labels are.
    std::string loop(const ast::ForStmt& f, const std::vector<std::string>& labels = {}) {
        const std::string has = disposes(f.init);
        std::string init = "(", out = has.empty() ? "" : "(block (" + has;
        for (const ast::StmtPtr& s : f.init) init += statement(*s) + " ";
        for (const std::string& l : labels) out += "(label " + text(l) + " ";
        out += "(for " + init + ") " + optional(f.condition) + " " + optional(f.update) + " " + list(f.body) + ")";
        return out + std::string(labels.size() + (has.empty() ? 0 : 2), ')');
    }
    std::string optional(const ast::ExprPtr& e) { return e ? value(*e) : "none"; }
    std::string label(const std::string& l) { return l.empty() ? "none" : text(l); }

    std::string statement(const ast::Stmt& stmt) {
        if (const auto* s = dynamic_cast<const ast::ExprStmt*>(&stmt)) return s->expr ? "(expr " + value(*s->expr) + ")" : "(block ())";
        if (const auto* v = dynamic_cast<const ast::VarDecl*>(&stmt)) {
            if (v->isUsing || v->isAwaitUsing) return std::string(v->isUsing ? "(using sync " : "(using async ") + text(v->name) + " " + named(*v->init, v->name) + ")";
            if (v->pattern) return std::string(v->isVar ? "(var-pattern " : v->isConst ? "(const-pattern " : "(let-pattern ") + pattern(*v->pattern) + " " + optional(v->init) + ")";
            return std::string(v->isVar ? "(var " : v->isConst ? "(const " : "(let ") + text(v->name) + " " + (v->init ? named(*v->init, v->name) : "none") + ")";
        }
        if (const auto* b = dynamic_cast<const ast::BlockStmt*>(&stmt)) {
            // A `with` is one: its names are looked for in its object by calls (parse/with_scope.h).
            return "(block " + list(b->stmts) + ")";
        }
        if (const auto* i = dynamic_cast<const ast::IfStmt*>(&stmt)) {
            return "(if " + value(*i->condition) + " " + list(i->thenBody) + " " + list(i->elseBody) + ")";
        }
        if (const auto* w = dynamic_cast<const ast::WhileStmt*>(&stmt)) return "(while " + value(*w->condition) + " " + list(w->body) + ")";
        if (const auto* d = dynamic_cast<const ast::DoWhileStmt*>(&stmt)) return "(do " + list(d->body) + " " + value(*d->condition) + ")";
        if (const auto* f = dynamic_cast<const ast::ForStmt*>(&stmt)) return loop(*f);
        if (const auto* j = dynamic_cast<const ast::BreakStmt*>(&stmt)) return "(break " + label(j->label) + ")";
        if (const auto* c = dynamic_cast<const ast::ContinueStmt*>(&stmt)) return "(continue " + label(c->label) + ")";
        if (const auto* r = dynamic_cast<const ast::ReturnStmt*>(&stmt)) return "(return " + optional(r->value) + ")";
        if (const auto* t = dynamic_cast<const ast::ThrowStmt*>(&stmt)) return "(throw " + value(*t->value) + ")";
        if (const auto* l = dynamic_cast<const ast::LabeledStmt*>(&stmt)) {
            std::vector<std::string> labels;
            const ast::Stmt* of = &stmt;
            for (const auto* in = l; in; in = dynamic_cast<const ast::LabeledStmt*>(of)) {
                labels.push_back(in->label);
                of = in->body.get();
            }
            if (const auto* f = dynamic_cast<const ast::ForStmt*>(of)) return loop(*f, labels);
            return "(label " + text(l->label) + " " + statement(*l->body) + ")";
        }
        if (const auto* t = dynamic_cast<const ast::TryStmt*>(&stmt)) {
            const std::string caught = t->hasCatch ? "(" + (t->catchPattern ? pattern(*t->catchPattern) : t->hasCatchParam ? text(t->catchName) : "none") + " " + list(t->catchBody) + ")" : "none";
            return "(try " + list(t->body) + " " + caught + " " + (t->hasFinally ? "(" + list(t->finallyBody) + ")" : "none") + ")";
        }
        if (const auto* s = dynamic_cast<const ast::SwitchStmt*>(&stmt)) {
            // Functions declared in a case are of the whole of it, and made before a case is looked for: (switch-declares (<statement> ...) ...).
            std::string makes, out = value(*s->discriminant) + " (";
            std::vector<const std::vector<ast::StmtPtr>*> bodies;
            for (const ast::SwitchCase& c : s->cases) bodies.push_back(&c.body);
            const std::set<const ast::FunctionDecl*> replaced = replacedIn(bodies);
            for (const ast::SwitchCase& c : s->cases) {
                for (const ast::StmtPtr& x : c.body) {
                    const auto* f = dynamic_cast<const ast::FunctionDecl*>(x.get());
                    if (f && !replaced.contains(f)) makes += "(let " + name(f->name) + " " + declaredFunction(*f) + ") ";
                }
            }
            for (const ast::SwitchCase& c : s->cases) out += "(" + optional(c.test) + " " + list(c.body, false, makes.empty()) + ") ";
            return (makes.empty() ? "(switch " : "(switch-declares (" + makes + ") ") + out + "))";
        }
        if (dynamic_cast<const ast::DebuggerStmt*>(&stmt)) return "(block ())";
        if (dynamic_cast<const ast::FunctionDecl*>(&stmt)) throw NotWritten{"a function in it"};
        if (dynamic_cast<const ast::ClassDecl*>(&stmt)) throw NotWritten{"a class in it"};
        if (const auto* f = dynamic_cast<const ast::ForOfStmt*>(&stmt)) {
            const std::string of = functions_ || f->isAwait ? value(*f->iterable) : ownKeys(*f->iterable);
            const char* how = functions_ ? (f->isAwait ? "(for-of await-" : "(for-of ") : f->isAwait ? "(await-values " : "(through-values ";
            // (dead <name> <expression>): the name is bound there, to nothing yet.
            return each(how, *f, f->deadName.empty() ? of : "(dead " + text(f->deadName) + " " + of + ")");
        }
        if (const auto* f = dynamic_cast<const ast::ForInStmt*>(&stmt)) return each(functions_ ? "(for-in " : "(through-keys ", *f, value(*f->object));
        throw NotWritten{"a statement of another kind"};
    }
    // (for-of <let, const, var or assign> <target> <what it goes through> (<statement> ...))
    template <class Loop>
    std::string each(const char* what, const Loop& f, const std::string& of) {
        const std::string to = f.pattern ? pattern(*f.pattern, !f.isConst && !f.isLet) : "(name " + name(f.name) + ")";
        return what + std::string(f.isVar ? "var " : f.isConst ? "const " : f.isLet ? "let " : "assign ") + to + " " + of + " " + list(f.body) + ")";
    }
    // What a loop goes through; `Object.keys(o)`, whose keys go no further than the loop, is (own-keys <Object> <o>).
    std::string ownKeys(const ast::Expr& e) {
        const auto* call = dynamic_cast<const ast::Call*>(&e);
        const auto* m = call ? dynamic_cast<const ast::MemberAccess*>(call->callee.get()) : nullptr;
        const auto* of = m ? dynamic_cast<const ast::Ident*>(m->object.get()) : nullptr;
        const bool keys = of && of->name == "Object" && m->property == "keys" && !m->optional && !call->optional && call->args.size() == 1 &&
                          !dynamic_cast<const ast::SpreadElement*>(call->args[0].get()) && !bound_.contains("Object");
        return keys ? "(own-keys " + value(*of) + " " + value(*call->args[0]) + ")" : value(e);
    }

    // Whether an assignment to a name is strict where its function is not: in a class (11.2.2), of a name that nothing binds.
    bool assignsStrictly(const std::string& n) const { return !functions_ && strict_ && !functionStrict_ && !n.empty() && !bound_.contains(n); }
    // formal/ takes it for as strict as the function.
    void assignsAsItsFunction(const std::string& n) const {
        if (assignsStrictly(n)) throw NotWritten{"a name that nothing binds, in a class of a function that is not strict"};
    }
    std::string name(const std::string& n) {
        if (n.starts_with('#')) throw NotWritten{"a private name"};
        if (n == "__bronze_direct_eval") throw NotWritten{"a direct `eval`"};
        if (n == "arguments") {
            usesArguments_ = true;
        }
        return text(n);
    }
    std::string values(const std::vector<ast::ExprPtr>& all) {
        std::string out = "(";
        for (const ast::ExprPtr& e : all) {
            const auto* spread = dynamic_cast<const ast::SpreadElement*>(e.get());
            if (!e) throw NotWritten{"an argument that is none"};
            out += (spread ? "(spread " + value(*spread->argument) + ")" : value(*e)) + " ";
        }
        return out + ")";
    }

    // What a `.`, a `[` or a `(` comes after. Parentheses end a chain with a `?.` in it.
    std::string before(const ast::Expr& e) {
        return e.parenthesized && ast::containsOptionalLink(e) ? "(parenthesized " + value(e) + ")" : value(e);
    }

    std::string object(const ast::ObjectLit& o) {
        if (o.isModuleNamespace) throw NotWritten{"an object literal of another kind"};
        // With a binding for the object where a method in it has `super`.
        std::string out = o.homeName.empty() ? "(object (" : "(object-home " + text(o.homeName) + " (";
        for (const ast::ObjectProp& p : o.props) {
            if (p.coverInitialized) throw NotWritten{"a pattern"};
            if (p.accessor != ast::AccessorKind::None || p.isMethod) {
                // (method <key> <function>) or (get <key> <function>); the key is `(string <text>)` or an expression after `computed`.
                const auto& f = dynamic_cast<const ast::FunctionExpr&>(*p.value);
                const auto* told = dynamic_cast<const ast::StringLit*>(p.keyExpr.get());
                const char* how = p.isMethod ? "method " : p.accessor == ast::AccessorKind::Getter ? "get " : "set ";
                const std::string key = told ? told->value : p.key;
                const std::string where = p.computed() && !told ? "computed " + value(*p.keyExpr) : "(string " + text(key) + ")";
                out += "(" + std::string(how) + where + " " + made(f, p.isMethod ? key : how + key) + ") ";
                continue;
            }
            if (const auto* spread = dynamic_cast<const ast::SpreadElement*>(p.value.get())) {
                out += "(spread " + value(*spread->argument) + ") ";
                continue;
            }
            const auto* written = dynamic_cast<const ast::StringLit*>(p.keyExpr.get());
            if (!p.computed() && !p.shorthand && p.key == "__proto__") out += "(proto " + value(*p.value) + ") ";
            else if (!p.computed()) out += "(is " + text(p.key) + " " + named(*p.value, p.key) + ") ";
            else if (written) out += "(is " + text(written->value) + " " + named(*p.value, written->value) + ") ";
            else out += (isNamedByKey(*p.value) ? "(method computed " : "(computed ") + value(*p.keyExpr) + " " + value(*p.value) + ") ";
        }
        return out + "))";
    }
    std::string array(const ast::ArrayLit& a) {
        bool whole = true, spreads = false;
        for (const ast::ExprPtr& x : a.elements) {
            whole = whole && x;
            spreads = spreads || dynamic_cast<const ast::SpreadElement*>(x.get());
        }
        std::string out = "(";
        for (const ast::ExprPtr& x : a.elements) {
            const auto* spread = dynamic_cast<const ast::SpreadElement*>(x.get());
            out += (spread ? "(spread " + value(*spread->argument) + ")" : optional(x)) + " ";
        }
        out += "))";
        if (spreads) return "(array-each " + out;
        if (whole && a.elements.size() <= 64) return "(array " + out;
        return "(array-of " + std::to_string(a.elements.size()) + " " + out;
    }

    // (tagged <function> <which it is> (<text or undefined> ...) (<raw text> ...) (<expression> ...)).
    // An empty function has its place among them for its number, which is what tells it apart (13.2.8.4).
    std::string tagged(const ast::TaggedTemplate& t) {
        const ast::TemplateLit& l = *t.templateLit;
        const auto at = templates_ ? templates_->find(js_steps::placeOfTemplate(t.span)) : Templates::const_iterator{};
        if (templates_ && at == templates_->end()) throw NotWritten{"a tagged template that is compiled to nothing"};
        const std::string which = templates_ ? std::to_string(at->second) : defined(false, "arrow", "", false, "plain ", [] { return std::pair{std::string("() none"), std::string("()")}; });
        std::string cooked, raw, given;
        for (size_t i = 0; i < l.quasis.size(); ++i) {
            const bool none = std::find(l.uncooked.begin(), l.uncooked.end(), i) != l.uncooked.end();
            cooked += none ? "undefined " : "(string " + text(l.quasis[i]) + ") ";
            raw += "(string " + text(l.rawQuasis[i]) + ") ";
        }
        const std::string tag = before(*t.tag);
        for (const ast::ExprPtr& e : l.exprs) given += value(*e) + " ";
        return (templates_ ? "(tagged-made " : "(tagged ") + tag + " " + which + " (" + cooked + ") (" + raw + ") (" + given + "))";
    }

    std::string value(const ast::Expr& e) {
        if (const auto* n = dynamic_cast<const ast::NumberLit*>(&e)) return bits(n->value);
        if (const auto* s = dynamic_cast<const ast::StringLit*>(&e)) return "(string " + text(s->value) + ")";
        if (const auto* b = dynamic_cast<const ast::BoolLit*>(&e)) return b->value ? "true" : "false";
        if (dynamic_cast<const ast::NullLit*>(&e)) return "null";
        if (dynamic_cast<const ast::UndefinedLit*>(&e)) return "undefined";
        if (const auto* i = dynamic_cast<const ast::BigIntLit*>(&e)) return "(bigint " + text(i->digits) + ")";
        if (const auto* i = dynamic_cast<const ast::Ident*>(&e)) {
            // 19.1.2, 19.1.1: neither can be changed.
            if (i->name == "NaN" && !bound_.contains("NaN")) return bits(std::numeric_limits<double>::quiet_NaN());
            if (i->name == "Infinity" && !bound_.contains("Infinity")) return bits(std::numeric_limits<double>::infinity());
            if (givenCount_ && i->name == "arguments") {
                usesArguments_ = true;
                return "(arguments-list)";
            }
            return "(name " + name(i->name) + ")";
        }
        if (const auto* t = dynamic_cast<const ast::TemplateLit*>(&e)) {
            std::string out = "(template";
            for (size_t i = 0; i < t->quasis.size(); ++i) {
                out += " (string " + text(t->quasis[i]) + ")";
                if (i < t->exprs.size()) out += " " + value(*t->exprs[i]);
            }
            return out + ")";
        }
        if (const auto* u = dynamic_cast<const ast::Unary*>(&e)) {
            const auto* of = dynamic_cast<const ast::Ident*>(u->operand.get());
            if (of && u->op == ast::UnaryOp::TypeOf && around_.contains(of->name)) return "(typeof-bound " + name(of->name) + ")";
            // A name that no scope binds is a property of the global object (9.1.1.4.7).
            if (of && u->op == ast::UnaryOp::Delete && !functions_ && !bound_.contains(of->name) && !bound_.contains("globalThis"))
                return "(unary delete (member (name " + text("globalThis") + ") " + text(of->name) + "))";
            if (of && (u->op == ast::UnaryOp::PreInc || u->op == ast::UnaryOp::PreDec || u->op == ast::UnaryOp::PostInc || u->op == ast::UnaryOp::PostDec)) {
                assignsAsItsFunction(of->name);
            }
            return "(unary " + std::string(ast::unaryOpName(u->op)) + " " + value(*u->operand) + ")";
        }
        if (const auto* b = dynamic_cast<const ast::Binary*>(&e)) {
            const auto* to = dynamic_cast<const ast::Ident*>(b->lhs.get());
            if (to && to->name.starts_with('#')) return "(private-in " + text(to->name) + " " + value(*b->rhs) + ")";
            const bool names = to && !to->parenthesized && (b->op == ast::BinaryOp::Assign || b->op == ast::BinaryOp::LogicalAndAssign ||
                                                             b->op == ast::BinaryOp::LogicalOrAssign || b->op == ast::BinaryOp::NullishAssign);
            if (to && b->op == ast::BinaryOp::Assign && assignsStrictly(to->name)) return "(strict-global " + name(to->name) + " " + (names ? named(*b->rhs, to->name) : value(*b->rhs)) + ")";
            // 19.1: where the code is not strict, to write one of these three does nothing.
            const bool isFixed = dynamic_cast<const ast::UndefinedLit*>(b->lhs.get()) || (to && (to->name == "NaN" || to->name == "Infinity") && !bound_.contains(to->name));
            if (isFixed && !functions_ && !strict_ && b->op == ast::BinaryOp::Assign) return value(*b->rhs);
            if (names || (to && ast::isAssignOp(b->op))) assignsAsItsFunction(to->name);
            const std::string left = value(*b->lhs);
            return "(binary " + std::string(ast::binaryOpName(b->op)) + " " + left + " " + (names ? named(*b->rhs, to->name) : value(*b->rhs)) + ")";
        }
        if (const auto* t = dynamic_cast<const ast::Ternary*>(&e)) {
            return "(cond " + value(*t->condition) + " " + value(*t->thenExpr) + " " + value(*t->elseExpr) + ")";
        }
        if (const auto* m = dynamic_cast<const ast::MemberAccess*>(&e)) {
            if (m->isPrivateDefine || m->isFieldDefine) throw NotWritten{"a field"};
            if (const auto* of = dynamic_cast<const ast::Ident*>(m->object.get()); givenCount_ && of && of->name == "arguments" && m->property == "length") {
                usesArguments_ = true;
                return "(arguments-length)";
            }
            // In a compiled function it is said what a name is that is no field: (private-kept <object> <name> <`method`, `get`, `set` or `both`>).
            if (const auto p = js_private::find(in_, m->property); m->isPrivate && !functions_ && !(p && p->kind == js_private::Name::Field)) {
                if (!p) throw NotWritten{"a private name no class around declares"};
                return (m->optional ? "(maybe-private-kept " : "(private-kept ") + before(*m->object) + " " + text(m->property) +
                       (p->kind == js_private::Name::Method ? " method)" : !p->setter ? " get)" : !p->getter ? " set)" : " both)");
            }
            if (m->isPrivate) return (m->optional ? "(maybe-private " : "(private ") + before(*m->object) + " " + text(m->property) + ")";
            if (const auto* of = dynamic_cast<const ast::Ident*>(m->object.get()); of && !m->optional && m->property == "prototype" && classes_.contains(of->name)) {
                return "(prototype-of " + text(of->name) + ")";
            }
            return (m->optional ? "(maybe-member " : "(member ") + before(*m->object) + " " + text(m->property) + ")";
        }
        if (const auto* m = dynamic_cast<const ast::IndexAccess*>(&e)) {
            if (m->isFieldDefine) throw NotWritten{"a field"};
            return (m->optional ? "(maybe-index " : "(index ") + before(*m->object) + " " + value(*m->index) + ")";
        }
        if (const auto* c = dynamic_cast<const ast::Call*>(&e)) {
            if (c->evalSite || c->isObjectRest) throw NotWritten{"a call of another kind"};
            if (const auto* m = dynamic_cast<const ast::MemberAccess*>(c->callee.get()); m && !m->optional && !m->isPrivate && consoleKept_) {
                const auto* of = dynamic_cast<const ast::Ident*>(m->object.get());
                const auto to = of && of->name == "console" ? ast::consoleStreamOf("console." + m->property) : ast::ConsoleStream::None;
                if (to != ast::ConsoleStream::None && c->optional) throw NotWritten{"an optional call of the console's"};
                const bool spreads = std::any_of(c->args.begin(), c->args.end(), [](const ast::ExprPtr& a) { return dynamic_cast<const ast::SpreadElement*>(a.get()); });
                if (to != ast::ConsoleStream::None) return std::string(to == ast::ConsoleStream::Err ? "(printerr" : "(print") + (spreads ? "-each " : " ") + values(c->args) + ")";
            }
            // Properties whose descriptors the text says all of: (define-own <object> (<key> <which attributes there are> <value>) ...).
            if (const auto* m = dynamic_cast<const ast::MemberAccess*>(c->callee.get()); m && !functions_ && !m->optional && !m->isPrivate && !c->optional) {
                const auto* of = dynamic_cast<const ast::Ident*>(m->object.get());
                if (const auto all = js_steps::definitions(*c, m->property); all && of && of->name == "Object" && !bound_.contains("Object")) {
                    std::string out = "(define-own " + value(*c->args[0]);
                    for (const js_steps::Definition& d : *all) out += " (" + text(d.key) + " " + text(d.operation) + " " + (d.value ? named(*d.value, "value") : "undefined") + ")";
                    return out + ")";
                }
            }
            return (c->optional ? "(maybe-call " : "(call ") + before(*c->callee) + " " + values(c->args) + ")";
        }
        if (const auto* n = dynamic_cast<const ast::NewExpr*>(&e)) return "(new " + value(*n->callee) + " " + values(n->args) + ")";
        if (dynamic_cast<const ast::ThisExpr*>(&e)) {
            usesThis_ = true;
            return functions_ ? "(name " + text("this") + ")" : self();
        }
        if (const auto* r = dynamic_cast<const ast::RegExpLit*>(&e)) return "(regexp " + text(r->pattern) + " " + text(r->flags) + ")";
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) return made(*f, {});
        if (const auto* c = dynamic_cast<const ast::ClassExpr*>(&e)) {
            return classOf(*c, c->name, c->superClass.get(), c->superName, c->homeSuffix, c->methods, c->name);
        }
        if (const auto* d = dynamic_cast<const ast::DestructuringAssign*>(&e)) return "(assign-pattern " + pattern(*d->pattern, true) + " " + value(*d->value) + ")";
        if (!functions_) {
            if (const auto* y = dynamic_cast<const ast::YieldExpr*>(&e)) {
                const char* how = y->isAwait ? "(awaited " : y->delegate ? (inAsync_ ? "(async-delegated " : "(delegated ") : inAsync_ ? "(async-yielded " : "(yielded ";
                return how + value(*y->argument) + ")";
            }
            if (dynamic_cast<const ast::NewTargetExpr*>(&e)) {
                if (inField_) return "undefined";  // 15.7.10: a field's value is that of a method, which is called
                return isArrow_ ? "(name " + text("new.target") + ")" : "(new-target)";
            }
            // (super-made <home> (<argument> ...) (<what the object gets of the class> ...)) and (super-of <this> <home> <key>)
            if (const auto* s = dynamic_cast<const ast::SuperCall*>(&e)) {
                if (!constructs_) throw NotWritten{"a `super()` of no constructor"};
                if (js_compare::constructorHides(*constructs_, true)) throw NotWritten{js_compare::kHides};
                const std::string args = values(s->args);
                // One that is not the first of its constructor for certain is (super-asked ...), which asks.
                return std::string(thisAsks_ ? "(super-asked flagged " : superAsks_ ? "(super-asked bound " : "(super-made ") + text(s->homeBinding) + " " + args + " (" + added(*constructs_, false) + "))";
            }
            if (const auto* s = dynamic_cast<const ast::SuperMember*>(&e)) {
                usesThis_ = true;
                return "(super-of " + self() + " " + text(s->homeBinding) + " " + (s->propertyExpr ? value(*s->propertyExpr) : "(string " + text(s->property) + ")") + ")";
            }
        }
        if (functions_) {
            if (dynamic_cast<const ast::NewTargetExpr*>(&e)) return "(name " + text("new.target") + ")";
            if (const auto* s = dynamic_cast<const ast::SuperCall*>(&e)) return "(super-call " + text(s->homeBinding) + " " + values(s->args) + ")";
            if (const auto* s = dynamic_cast<const ast::SuperMember*>(&e)) {
                return "(super " + text(s->homeBinding) + " " + (s->propertyExpr ? value(*s->propertyExpr) : "(string " + text(s->property) + ")") + ")";
            }
            if (const auto* y = dynamic_cast<const ast::YieldExpr*>(&e)) {
                const char* how = y->isAwait ? "(await " : y->delegate ? (inAsync_ ? "(async-yield-each " : "(yield-each ") : inAsync_ ? "(async-yield " : "(yield ";
                return how + value(*y->argument) + ")";
            }
        }
        if (const auto* o = dynamic_cast<const ast::ObjectLit*>(&e)) return object(*o);
        if (const auto* a = dynamic_cast<const ast::ArrayLit*>(&e)) return array(*a);
        if (const auto* t = dynamic_cast<const ast::TaggedTemplate*>(&e)) return tagged(*t);
        throw NotWritten{"an expression of another kind"};
    }

    bool consoleKept_;
    const std::set<std::string>& bound_;
    const std::set<std::string> around_;
    bool usesThis_ = false;
    std::vector<std::string>* functions_ = nullptr;  // of a whole script
    Which which_;                                    // of one that is compiled
    const Templates* templates_ = nullptr;
    bool inField_ = false;
    bool isArrow_ = false;
    std::vector<const std::vector<ast::ClassMethod>*> in_;       // the elements of the classes it is written in, the innermost last
    const std::vector<ast::ClassMethod>* constructs_ = nullptr;  // the class it, or what the arrow is in, is the constructor of, if that extends another
    bool superAsks_ = false;                         // and whether a `super()` of that may run after another,
    bool thisAsks_ = false;                          // or is in an arrow: then `this` is a variable, and another says whether it has a value
    bool strict_ = false;                            // what is written now
    bool functionStrict_ = false;                    // and the function that it is in, if that is compiled
    bool usesArguments_ = false;
    bool givesNewTarget_ = false;                    // to an arrow in it, by a binding made before anything of the source is done
    std::unordered_set<std::string> rebound_;        // of one that is compiled: every name that is bound to more than one value in it, or twice
    std::set<std::string> classes_;                  // the classes declared around what is written, in the same function, that are not
    // It is compiled to one that may be given how many `arguments` there are instead of them, and has this many parameters for them.
    const std::optional<size_t> givenCount_;
    bool inAsync_ = false;
};

// What the function takes for granted of the scopes around it, a line for each
// name: (<name> <`unasked` if it is read without asking whether it has a value>
// <`fixed` if nothing may write it while the function runs> <`constant` if it is taken for a `const`>
// <the number it is taken for, or `none`> (<place> ...)), and a place
// (<`closure` or `module`> <how many records up> <slot>) or (function <which>).
std::string outside(const js_compare::Needs& needs) {
    std::map<std::string, std::string> places;
    for (const auto& [at, name] : needs.places) {
        using js_compare::Place;
        if (at.of == Place::Function) places[name] += "(function " + std::to_string(at.slot) + ")";
        else if (at.of == Place::Closure || at.of == Place::Module) {
            places[name] += std::string(at.of == Place::Closure ? "(closure " : "(module ") + std::to_string(at.up) + " " + std::to_string(at.slot) + ")";
        } else {
            places[name] += "(global)";
        }
    }
    std::string out = "(";
    for (const auto& [name, use] : needs.uses) {
        if (use.function) places[name] += "(function " + std::to_string(*use.function) + ")";
        out += "\n  (" + text(name == "this" ? Source::kThis : name) + (use.initialized ? " unasked " : " asked ") + (use.fixed ? "fixed " : "moves ") + (use.constant ? "constant " : "none ") + (use.number ? bits(*use.number) : "none") + " (" + places[name] + "))";
    }
    return out + ")";
}

}  // namespace

std::string exportScript(const std::string& path, const std::string& source, bool strict) {
    const std::string head = " " + text(path) + (strict ? " strict " : " sloppy ");
    SourceSet sources;
    DiagnosticSink diags;
    const SourceBuffer& buffer = sources.add(path, source);
    std::vector<Token> tokens = Lexer(buffer, diags).setHtmlComments(true).lex();
    std::unique_ptr<ast::Module> script;
    if (!diags.hasErrors()) {
        Parser parser(std::move(tokens), diags);
        parser.setScriptGoal(true).setClassicScript(true).setKeepsAsWritten(true);
        script = parser.parseModule(path, strict);
    }
    if (!script || diags.hasErrors()) return "(refused" + head + ")\n";
    try {
        if (script->hasOpenNames) with_scope::resolveNames(*script, 0, diags);
        // Names are the global object's here, `NaN` too.
        const std::set<std::string> bound{"NaN", "Infinity"};
        return "(script" + head + Source(false, bound, {}).script(*script) + ")\n";
    } catch (const NotWritten& n) {
        return "(unwritten" + head + text(n.why) + ")\n";
    }
}

std::string exportFunctions(const ast::Module& source, const il::Module& compiledModule) {
    const std::optional<il::Module> back = withLoopsBack(compiledModule);
    const il::Module& lowered = back ? *back : compiledModule;
    js_compare::Program program(source, lowered);
    // Every name that some scope of the program binds; the reader sees to it
    // that a function reads none that is not its own.
    const js_compare::SourceFacts facts = js_compare::factsOf(source);
    std::string out = "(bound";
    for (const std::string& n : facts.bound) out += " " + text(n);
    out += ")\n(module " + std::to_string(slotsOfModule(lowered)) + ")\n";
    // A function made in the source, by the number of the one it is compiled to.
    const Source::Which which = [&](const ast::Node* node, const std::string& own) {
        const std::optional<uint32_t> f = program.functionOf(node);
        if (!f) throw NotWritten{"a function in it that is not compiled once"};
        const bool usesOwn = !own.empty() && program.of(*f).needs.uses.contains(own);
        // To write it throws as a `const` does in strict code, and else does nothing (9.1.1.1.5).
        const auto* itself = dynamic_cast<const ast::FunctionExpr*>(node);
        if (usesOwn && itself && !itself->strict && ast::getDeeplyReboundNames(itself->body).contains(own)) throw NotWritten{"a function that writes the name it has in itself"};
        return Source::Made{*f, program.of(*f).needs.uses.contains("this"), usesOwn};
    };
    // Code that was read in (js_import.h) does not ask for the object of a template before it makes it.
    Source::Templates templates;
    for (const il::Op op : {il::Op::TemplateCached, il::Op::TemplateObject}) {
        std::set<int32_t> known;
        for (const auto& [_, site] : templates) known.insert(site);
        for (const il::Function& fn : lowered.functions) {
            for (const il::Block& b : fn.blocks) {
                for (const il::Instruction& i : b.instructions) {
                    if (i.op == op && !known.contains(i.immI32)) templates.emplace(js_steps::placeOfTemplate(i.span), i.immI32);
                }
            }
        }
    }
    std::vector<const js_compare::Needs*> needs(lowered.functions.size(), nullptr);
    std::vector<std::string> maker(lowered.functions.size(), "none");
    for (uint32_t index = 0; index < lowered.functions.size(); ++index) {
        const il::Function& fn = lowered.functions[index];
        if (fn.isExternal) continue;
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& i : b.instructions) {
                if (i.op == il::Op::CreateFunction) maker.at(i.calleeIndex) = std::to_string(index);
            }
        }
        if (fn.isCoroutineBody() || (!fn.isEntryPoint && fn.sourceEnd == 0)) continue;
        needs[index] = &program.of(index).needs;
        const uint32_t makes = startedBy(fn).value_or(index);
        for (const auto& [made, at] : needs[index]->unmade) maker.at(made) = std::to_string(makes);
    }
    // The comparison does not come to every one where it stops at something it does not cover. One that a body declares is made as that begins.
    std::map<uint32_t, std::map<uint32_t, Spot>> declares;
    for (uint32_t index = 0; index < lowered.functions.size(); ++index) {
        if (!needs[index]) continue;
        const il::Function& fn = lowered.functions[index];
        const ast::Node* node = fn.isEntryPoint ? nullptr : program.nodeOf(index);
        const auto* declared = dynamic_cast<const ast::FunctionDecl*>(node);
        const auto* made = dynamic_cast<const ast::FunctionExpr*>(node);
        if (!fn.isEntryPoint && !declared && !made) continue;
        const uint32_t makes = startedBy(fn).value_or(index);
        const il::Function& runs = lowered.functions.at(makes);
        if (runs.blocks.empty() || runs.blocks[0].instructions.empty()) continue;
        for (const auto& statement : fn.isEntryPoint ? source.body : declared ? declared->body : made->body) {
            const auto* d = dynamic_cast<const ast::FunctionDecl*>(statement.get());
            const std::optional<uint32_t> f = d ? program.functionOf(d) : std::nullopt;
            if (!f || maker.at(*f) != "none") continue;
            maker.at(*f) = std::to_string(makes);
            declares[index].emplace(*f, Spot{0, runs.blocks[0].instructions.size() - 1});
        }
    }
    for (uint32_t index = 0; index < lowered.functions.size(); ++index) {
        if (!needs[index]) continue;
        const il::Function& fn = lowered.functions[index];
        std::string unmade = "(", later = "(";
        const il::Function& runs_ = startedBy(fn) ? lowered.functions.at(*startedBy(fn)) : fn;
        const auto spot = [](uint32_t made, const Spot& at) {
            return "(" + std::to_string(made) + " " + std::to_string(at.first) + " " + std::to_string(at.second) + ")";
        };
        for (const auto& [made, at] : needs[index]->unmade) {
            if (!needs[index]->reached.contains(made)) unmade += spot(made, at);
        }
        for (const auto& [made, at] : declares[index]) unmade += spot(made, at);
        for (const auto& [made, found] : needs[index]->reached) {
            if (const auto at = spotOf(runs_, made, found)) (needs[index]->unmade.contains(made) ? unmade : later) += spot(made, *at);
        }
        const ast::Node* node = fn.isEntryPoint ? nullptr : program.nodeOf(index);
        const std::optional<bool> extends = classExtends(node);
        const std::string head = std::to_string(index) + " " + (fn.isEntryPoint ? "top" : maker[index]) + " " +
                                 (!extends ? "plain " : *extends ? "extending " : "class ") +
                                 text(fn.isEntryPoint ? "the top level" : fn.displayName.empty() ? fn.name : fn.displayName);
        const std::string tail = "\n " + outside(*needs[index]) + "\n " + unmade + ")\n " + later + "))\n";
        bool hasBody = false;
        uint32_t bodyIndex = 0;
        if (const std::optional<uint32_t> started = startedBy(fn)) {
            hasBody = true;
            bodyIndex = *started;
        }
        const std::string by = fn.isEntryPoint ? " (top " + std::to_string(index) + ")" : " " + std::to_string(index);
        const std::string ofBody = hasBody ? std::to_string(bodyIndex) + by + " plain " + text((fn.displayName.empty() ? fn.name : fn.displayName) + ", its body") : "";
        try {
            const il::Function& its_ = hasBody ? lowered.functions.at(bodyIndex) : fn;
            const bool hasCounted = its_.argumentsIsCount;
            const size_t countedVal = hasCounted ? (its_.params.size() - its_.firstSourceParam()) : 0;
            Source writes(facts.consoleKept && !facts.bound.contains("console"), facts.bound, {}, hasCounted ? std::optional<size_t>(countedVal) : std::nullopt);
            writes.templates(&templates);
            if (fn.needsArguments || its_.needsArguments) writes.takesArguments();
            if (const auto at = facts.classes.find(node); at != facts.classes.end()) writes.within(at->second);
            std::string its;
            js_il_detail::JsFunction js;
            const std::vector<ast::Param> none;
            if (fn.isEntryPoint) {
                if (!source.scriptStrictness.empty()) throw NotWritten{"scripts of more than one kind"};
                js.params = &none;
                js.body = &source.body;
                js.isAsync = hasBody;  // one that awaits
                its = writes.function(js, source.strict, false, which);
            } else if (extends) {
                const auto* declared = dynamic_cast<const ast::ClassDecl*>(node);
                const auto& elements = declared ? declared->methods : dynamic_cast<const ast::ClassExpr*>(node)->methods;
                if (facts.constructedInArrows.contains(&elements)) writes.superInArrow();
                else if (*extends && asksForFirst(lowered, fn)) writes.superAsks();
                its = writes.constructor(elements, *extends, which);
            } else {
                const auto* declared = dynamic_cast<const ast::FunctionDecl*>(node);
                const auto* made = dynamic_cast<const ast::FunctionExpr*>(node);
                if (!declared && !made) throw NotWritten{"no one function of the source"};
                if (const auto at = facts.constructs.find(node); at != facts.constructs.end() && facts.constructedInArrows.contains(at->second)) writes.superInArrow(at->second);
                js.params = declared ? &declared->params : &made->params;
                js.body = declared ? &declared->body : &made->body;
                js.isAsync = declared ? declared->isAsync : made->isAsync;
                js.isGenerator = declared ? declared->isGenerator : made->isGenerator;
                its = writes.function(js, declared ? declared->strict : made->strict, made && made->isArrow, which);
            }
            // One that can stop is two functions: one that a call runs, which starts the other, its body, with what it is given.
            // (starts <kind> <`this` if it gives that on, else `none`> <how many parameters> <the body's function>)
            if (js.isAsync || js.isGenerator) {
                if (!hasBody) throw NotWritten{"a generator or an async function without a body of its own"};
                const std::string of = !js.isGenerator ? "async " : js.isAsync ? "async-generator " : "generator ";
                const std::string starts = "\n (starts " + of + (writes.givenThis() ? "this " : "none ") + std::to_string(writes.givenArguments() ? 1 + (hasCounted ? countedVal : js.params->size()) : js.params->size()) + " " + std::to_string(bodyIndex) +
                                           ")\n " + compiled(lowered, fn) + "\n " + outside(*needs[index]) + "\n () ())\n";
                const std::string runs = "\n (coroutine " + of + its + ")\n " + compiled(lowered, lowered.functions.at(bodyIndex)) + tail;
                out += "(function " + head + starts + "(function " + ofBody + runs;
                continue;
            }
            out += "(function " + head + "\n " + its + "\n " + compiled(lowered, fn) + tail;
        } catch (const NotWritten& n) {
            out += "(skipped " + head + " " + text(n.why) + tail;
            if (hasBody) out += "(skipped " + ofBody + " " + text(n.why) + tail;
        }
    }
    return out;
}

}  // namespace bronze::check
