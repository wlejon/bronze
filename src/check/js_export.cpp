#include "check/js_export.h"

#include "check/js_comparison.h"
#include "check/js_loops_back.h"
#include "check/prove_js_il_find.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <set>
#include <utility>
#include <vector>

namespace bronze::check {

namespace {

struct NotWritten {
    std::string why;
};

// The code units of text as the compiler keeps it: UTF-8, where a surrogate
// without its other half is written like any code point of three bytes.
std::string text(const std::string& s) {
    std::string out = "'";
    const auto unit = [&](uint32_t u) {
        char hex[5];
        std::snprintf(hex, sizeof hex, "%04x", u);
        out += hex;
    };
    for (size_t i = 0; i < s.size();) {
        const auto at = [&](size_t k) { return k < s.size() ? static_cast<uint32_t>(static_cast<unsigned char>(s[k])) : 0u; };
        const uint32_t b = at(i);
        uint32_t c = b;
        size_t n = 1;
        if (b >= 0xF0) {
            c = (b & 7) << 18 | (at(i + 1) & 63) << 12 | (at(i + 2) & 63) << 6 | (at(i + 3) & 63);
            n = 4;
        } else if (b >= 0xE0) {
            c = (b & 15) << 12 | (at(i + 1) & 63) << 6 | (at(i + 2) & 63);
            n = 3;
        } else if (b >= 0xC0) {
            c = (b & 31) << 6 | (at(i + 1) & 63);
            n = 2;
        }
        i += n;
        if (c >= 0x10000) {
            unit(0xD800 + ((c - 0x10000) >> 10));
            unit(0xDC00 + ((c - 0x10000) & 0x3FF));
        } else {
            unit(c);
        }
    }
    return out;
}

std::string bits(double d) { return "#" + std::to_string(std::bit_cast<uint64_t>(d)); }

class Source {
public:
    using Which = std::function<uint32_t(const ast::Node*, const std::string&)>;
    // `consoleKept`: `console` is what it is at the start, and no name of the program's.
    // `bound`: what any scope of the program binds; `around`: what those around the function do, of what is in it.
    Source(bool consoleKept, const std::set<std::string>& bound, std::set<std::string> around)
        : consoleKept_(consoleKept), bound_(bound), around_(std::move(around)) {}
    // `which`: the number of the compiled function that one made in it is, told its node and the name it has in itself.
    std::string function(const js_il_detail::JsFunction& js, bool strict, bool isArrow, Which which) {
        if (js.isAsync || js.isGenerator) throw NotWritten{"a generator or an async function"};
        which_ = std::move(which);
        strict_ = strict;
        const std::string body = list(*js.body, true);
        if (usesThis_ && isArrow) throw NotWritten{"the `this` around an arrow"};
        std::string out = std::string(strict ? "(strict " : "(sloppy ") + (usesThis_ ? "this (" : "none (");
        for (const ast::Param& p : *js.params) {
            if (p.pattern || p.defaultValue || p.isRest) throw NotWritten{"a parameter that is more than a name"};
            out += text(p.name) + " ";
        }
        return out + ") " + body + ")";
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
    // (define <mode> <kind> <plain, generator, async or async-generator> <name> <whether it has its name in a scope of its own>
    // (<parameter> ...) <the rest parameter> <whether it uses `arguments`> (<statement> ...))
    // and, where it is made, (function <which>).
    std::string made(const std::vector<ast::Param>& params, const std::vector<ast::StmtPtr>& body, bool strict, const char* kind, const std::string& called,
                     bool named, bool isAsync, bool isGenerator) {
        if (!functions_) throw NotWritten{"a function in it"};
        const char* suspends = isAsync ? (isGenerator ? "async-generator " : "async ") : isGenerator ? "generator " : "plain ";
        const Asynchronous around(inAsync_, isAsync);
        return defined(strict, kind, called, named, suspends, [&] {
            // A parameter is `<name>`, or (param <target> <default>).
            std::string in = "(", rest = "none";
            for (const ast::Param& p : params) {
                if (p.isRest) rest = p.pattern ? pattern(*p.pattern) : text(p.name);
                else if (!p.pattern && !p.defaultValue) in += text(p.name) + " ";
                else in += "(param " + (p.pattern ? pattern(*p.pattern) : "(name " + text(p.name) + ")") + " " + defaultOf(p.defaultValue, p.pattern ? "" : p.name) + ") ";
            }
            return std::pair{in + ") " + rest, list(body, true)};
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
    std::string pattern(const ast::BindingPattern& p) {
        if (!functions_) throw NotWritten{"a pattern"};
        std::string out = p.isObject ? "(object-pattern" : "(array-pattern";
        for (const ast::PatternElement& e : p.elements) {
            if (!e.pattern && !e.target && e.name.empty()) {
                out += " none";
                continue;
            }
            const auto key = [&] { return e.keyExpr ? "(computed " + value(*e.keyExpr) + ") " : "(string " + text(e.key) + ") "; };
            const std::string its = e.isRest ? "(rest " : p.isObject ? "(element " + key() : "(element ";
            const std::string to = e.pattern ? pattern(*e.pattern) : e.target ? value(*e.target) : "(name " + name(e.name) + ")";
            out += " " + its + to + (e.isRest ? "" : " " + defaultOf(e.defaultValue, e.pattern || e.target ? "" : e.name)) + ")";
        }
        return out + ")";
    }

    // (class <name> <heritage> <suffix of its home bindings> <constructor> <elements of an
    // instance> <static elements> (<element> ...)): the two in the middle are functions
    // that are called on what gets the elements, or `none`.
    std::string classOf(const std::string& name, const ast::Expr* superClass, const std::string& superName, const std::string& homeSuffix,
                        const std::vector<ast::ClassMethod>& elements, const std::string& shown) {
        if (!functions_) throw NotWritten{"a class in it"};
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
                    else if (kept) body += "(expr (define-field (name " + text(keyName(at)) + ") " + (m.init && isUnnamed(*m.init) ? "named " : "as-is ") + v + ")) ";
                    else body += "(expr (define-field (string " + text(key) + ") as-is " + v + ")) ";
                }
                return std::pair{std::string("() none"), body + ")"};
            });
        }
        strict_ = wasStrict;
        return "(class " + (name.empty() ? "none" : text(name)) + " " + base + " " + text(homeSuffix) + " " + ctor + " " + its + " " + ofClass + " (" + all + "))";
    }
    // 8.4.2 IsAnonymousFunctionDefinition
    static bool isUnnamed(const ast::Expr& e) {
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) return f->name.empty();
        const auto* c = dynamic_cast<const ast::ClassExpr*>(&e);
        return c && c->name.empty();
    }
    std::string made(const ast::FunctionExpr& f, const std::string& called) {
        const bool own = f.kind == ast::FunctionKind::Normal && !f.name.empty();
        if (!functions_) return "(function " + std::to_string(which_(&f, own ? f.name : std::string())) + ")";
        const char* kind = f.isArrow ? "arrow" : f.kind == ast::FunctionKind::Normal ? "normal" : "method";
        return made(f.params, f.body, f.strict, kind, own ? f.name : called, own, f.isAsync, f.isGenerator);
    }
    // A value something is named by, which gives a function without a name that (8.4.5).
    std::string named(const ast::Expr& e, const std::string& by) {
        if (!isUnnamed(e)) return value(e);
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) return made(*f, by);
        const auto& c = dynamic_cast<const ast::ClassExpr&>(e);
        return classOf(c.name, c.superClass.get(), c.superName, c.homeSuffix, c.methods, by);
    }

    // `isBody`: of a function or a script. There a function declared is a `var`,
    // made before anything else; in a block it is a `let` that is, which only
    // strict code has so (B.3.2).
    std::string list(const std::vector<ast::StmtPtr>& body, bool isBody = false) {
        std::string first, out;
        for (const ast::StmtPtr& s : body) {
            const auto* f = dynamic_cast<const ast::FunctionDecl*>(s.get());
            if (!f) {
                if (const auto* c = dynamic_cast<const ast::ClassDecl*>(s.get())) {
                    out += "(let " + text(c->name) + " " + classOf(c->name, c->superClass.get(), c->superName, c->homeSuffix, c->methods, c->name) + ") ";
                } else if (s) {
                    out += statement(*s) + " ";
                }
                continue;
            }
            if (!isBody && !strict_) throw NotWritten{"a function in a block of code that is not strict"};
            const std::string fn = functions_ ? made(f->params, f->body, f->strict, "normal", f->name, false, f->isAsync, f->isGenerator)
                                              : "(function " + std::to_string(which_(f, {})) + ")";
            const std::string x = name(f->name);
            first += isBody ? "(var " + x + " none) (expr (binary = (name " + x + ") " + fn + ")) " : "(let " + x + " " + fn + ") ";
        }
        return "(" + first + out + ")";
    }
    std::string optional(const ast::ExprPtr& e) { return e ? value(*e) : "none"; }
    std::string label(const std::string& l) { return l.empty() ? "none" : text(l); }

    std::string statement(const ast::Stmt& stmt) {
        if (const auto* s = dynamic_cast<const ast::ExprStmt*>(&stmt)) return s->expr ? "(expr " + value(*s->expr) + ")" : "(block ())";
        if (const auto* v = dynamic_cast<const ast::VarDecl*>(&stmt)) {
            if (v->isUsing || v->isAwaitUsing) throw NotWritten{"`using`"};
            if (v->pattern) return std::string(v->isVar ? "(var-pattern " : v->isConst ? "(const-pattern " : "(let-pattern ") + pattern(*v->pattern) + " " + optional(v->init) + ")";
            return std::string(v->isVar ? "(var " : v->isConst ? "(const " : "(let ") + text(v->name) + " " + (v->init ? named(*v->init, v->name) : "none") + ")";
        }
        if (const auto* b = dynamic_cast<const ast::BlockStmt*>(&stmt)) {
            if (b->isWith) throw NotWritten{"`with`"};
            return "(block " + list(b->stmts) + ")";
        }
        if (const auto* i = dynamic_cast<const ast::IfStmt*>(&stmt)) {
            return "(if " + value(*i->condition) + " " + list(i->thenBody) + " " + list(i->elseBody) + ")";
        }
        if (const auto* w = dynamic_cast<const ast::WhileStmt*>(&stmt)) return "(while " + value(*w->condition) + " " + list(w->body) + ")";
        if (const auto* d = dynamic_cast<const ast::DoWhileStmt*>(&stmt)) return "(do " + list(d->body) + " " + value(*d->condition) + ")";
        if (const auto* f = dynamic_cast<const ast::ForStmt*>(&stmt)) {
            return "(for " + list(f->init) + " " + optional(f->condition) + " " + optional(f->update) + " " + list(f->body) + ")";
        }
        if (const auto* j = dynamic_cast<const ast::BreakStmt*>(&stmt)) return "(break " + label(j->label) + ")";
        if (const auto* c = dynamic_cast<const ast::ContinueStmt*>(&stmt)) return "(continue " + label(c->label) + ")";
        if (const auto* r = dynamic_cast<const ast::ReturnStmt*>(&stmt)) return "(return " + optional(r->value) + ")";
        if (const auto* t = dynamic_cast<const ast::ThrowStmt*>(&stmt)) return "(throw " + value(*t->value) + ")";
        if (const auto* l = dynamic_cast<const ast::LabeledStmt*>(&stmt)) return "(label " + text(l->label) + " " + statement(*l->body) + ")";
        if (const auto* t = dynamic_cast<const ast::TryStmt*>(&stmt)) {
            const std::string caught = t->hasCatch ? "(" + (t->catchPattern ? pattern(*t->catchPattern) : t->hasCatchParam ? text(t->catchName) : "none") + " " + list(t->catchBody) + ")" : "none";
            return "(try " + list(t->body) + " " + caught + " " + (t->hasFinally ? "(" + list(t->finallyBody) + ")" : "none") + ")";
        }
        if (const auto* s = dynamic_cast<const ast::SwitchStmt*>(&stmt)) {
            std::string out = "(switch " + value(*s->discriminant) + " (";
            for (const ast::SwitchCase& c : s->cases) {
                for (const ast::StmtPtr& x : c.body) {
                    if (dynamic_cast<const ast::FunctionDecl*>(x.get())) throw NotWritten{"a function in a `switch`"};
                }
            }
            for (const ast::SwitchCase& c : s->cases) out += "(" + optional(c.test) + " " + list(c.body) + ") ";
            return out + "))";
        }
        if (dynamic_cast<const ast::DebuggerStmt*>(&stmt)) return "(block ())";
        if (dynamic_cast<const ast::FunctionDecl*>(&stmt)) throw NotWritten{"a function in it"};
        if (dynamic_cast<const ast::ClassDecl*>(&stmt)) throw NotWritten{"a class in it"};
        if (const auto* f = dynamic_cast<const ast::ForOfStmt*>(&stmt)) {
            if (!functions_) throw NotWritten{"`for` of"};
            if (f->isUsing || f->isAwaitUsing) throw NotWritten{"`using`"};
            return each(f->isAwait ? "(for-of await-" : "(for-of ", *f, *f->iterable);
        }
        if (const auto* f = dynamic_cast<const ast::ForInStmt*>(&stmt)) {
            if (!functions_) throw NotWritten{"`for` in"};
            return each("(for-in ", *f, *f->object);
        }
        throw NotWritten{"a statement of another kind"};
    }
    // (for-of <let, const, var or assign> <target> <what it goes through> (<statement> ...))
    template <class Loop>
    std::string each(const char* what, const Loop& f, const ast::Expr& of) {
        const std::string to = f.pattern ? pattern(*f.pattern) : "(name " + name(f.name) + ")";
        return what + std::string(f.isVar ? "var " : f.isConst ? "const " : f.isLet ? "let " : "assign ") + to + " " + value(of) + " " + list(f.body) + ")";
    }

    std::string name(const std::string& n) {
        if (n.starts_with('#')) throw NotWritten{"a private name"};
        if (n == "__bronze_direct_eval") throw NotWritten{"a direct `eval`"};
        if (n == "arguments") {
            if (!functions_) throw NotWritten{"`arguments`"};
            usesArguments_ = true;
        }
        return text(n);
    }
    std::string values(const std::vector<ast::ExprPtr>& all) {
        std::string out = "(";
        for (const ast::ExprPtr& e : all) {
            const auto* spread = dynamic_cast<const ast::SpreadElement*>(e.get());
            if (!e || (spread && !functions_)) throw NotWritten{"spread arguments"};
            out += (spread ? "(spread " + value(*spread->argument) + ")" : value(*e)) + " ";
        }
        return out + ")";
    }

    // What a `.`, a `[` or a `(` comes after. Parentheses end a chain with a `?.` in it.
    std::string before(const ast::Expr& e) {
        return e.parenthesized && ast::containsOptionalLink(e) ? "(parenthesized " + value(e) + ")" : value(e);
    }

    std::string object(const ast::ObjectLit& o) {
        if (o.isModuleNamespace || (!o.homeName.empty() && !functions_)) throw NotWritten{"an object literal of another kind"};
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
            else out += (functions_ && isUnnamed(*p.value) ? "(method computed " : "(computed ") + value(*p.keyExpr) + " " + value(*p.value) + ") ";
        }
        return out + "))";
    }
    std::string array(const ast::ArrayLit& a) {
        bool whole = true, spreads = false;
        for (const ast::ExprPtr& x : a.elements) {
            whole = whole && x;
            spreads = spreads || dynamic_cast<const ast::SpreadElement*>(x.get());
        }
        if (spreads && !whole) throw NotWritten{"an array literal with a spread and a hole"};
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
        const std::string which = defined(false, "arrow", "", false, "plain ", [] { return std::pair{std::string("() none"), std::string("()")}; });
        std::string cooked, raw, given;
        for (size_t i = 0; i < l.quasis.size(); ++i) {
            const bool none = std::find(l.uncooked.begin(), l.uncooked.end(), i) != l.uncooked.end();
            cooked += none ? "undefined " : "(string " + text(l.quasis[i]) + ") ";
            raw += "(string " + text(l.rawQuasis[i]) + ") ";
        }
        const std::string tag = before(*t.tag);
        for (const ast::ExprPtr& e : l.exprs) given += value(*e) + " ";
        return "(tagged " + tag + " " + which + " (" + cooked + ") (" + raw + ") (" + given + "))";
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
            return "(unary " + std::string(ast::unaryOpName(u->op)) + " " + value(*u->operand) + ")";
        }
        if (const auto* b = dynamic_cast<const ast::Binary*>(&e)) {
            const auto* to = dynamic_cast<const ast::Ident*>(b->lhs.get());
            if (functions_ && to && to->name.starts_with('#')) return "(private-in " + text(to->name) + " " + value(*b->rhs) + ")";
            const bool names = to && !to->parenthesized && (b->op == ast::BinaryOp::Assign || b->op == ast::BinaryOp::LogicalAndAssign ||
                                                             b->op == ast::BinaryOp::LogicalOrAssign || b->op == ast::BinaryOp::NullishAssign);
            const std::string left = value(*b->lhs);
            return "(binary " + std::string(ast::binaryOpName(b->op)) + " " + left + " " + (names ? named(*b->rhs, to->name) : value(*b->rhs)) + ")";
        }
        if (const auto* t = dynamic_cast<const ast::Ternary*>(&e)) {
            return "(cond " + value(*t->condition) + " " + value(*t->thenExpr) + " " + value(*t->elseExpr) + ")";
        }
        if (const auto* m = dynamic_cast<const ast::MemberAccess*>(&e)) {
            if (functions_ && m->isPrivate) return (m->optional ? "(maybe-private " : "(private ") + before(*m->object) + " " + text(m->property) + ")";
            if (m->isPrivate || m->isPrivateDefine || m->isFieldDefine) throw NotWritten{"a private name"};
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
                if (to != ast::ConsoleStream::None) return (to == ast::ConsoleStream::Err ? "(printerr " : "(print ") + values(c->args) + ")";
            }
            return (c->optional ? "(maybe-call " : "(call ") + before(*c->callee) + " " + values(c->args) + ")";
        }
        if (const auto* n = dynamic_cast<const ast::NewExpr*>(&e)) return "(new " + value(*n->callee) + " " + values(n->args) + ")";
        if (dynamic_cast<const ast::ThisExpr*>(&e)) {
            usesThis_ = true;
            return functions_ ? "(name " + text("this") + ")" : "this";
        }
        if (const auto* r = dynamic_cast<const ast::RegExpLit*>(&e)) return "(regexp " + text(r->pattern) + " " + text(r->flags) + ")";
        if (const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e)) return made(*f, {});
        if (const auto* c = dynamic_cast<const ast::ClassExpr*>(&e)) {
            return classOf(c->name, c->superClass.get(), c->superName, c->homeSuffix, c->methods, c->name);
        }
        if (functions_) {
            if (dynamic_cast<const ast::NewTargetExpr*>(&e)) return "(name " + text("new.target") + ")";
            if (const auto* s = dynamic_cast<const ast::SuperCall*>(&e)) return "(super-call " + text(s->homeBinding) + " " + values(s->args) + ")";
            if (const auto* s = dynamic_cast<const ast::SuperMember*>(&e)) {
                return "(super " + text(s->homeBinding) + " " + (s->propertyExpr ? value(*s->propertyExpr) : "(string " + text(s->property) + ")") + ")";
            }
            if (const auto* d = dynamic_cast<const ast::DestructuringAssign*>(&e)) return "(assign-pattern " + pattern(*d->pattern) + " " + value(*d->value) + ")";
            if (const auto* t = dynamic_cast<const ast::TaggedTemplate*>(&e)) return tagged(*t);
            if (const auto* y = dynamic_cast<const ast::YieldExpr*>(&e)) {
                const char* how = y->isAwait ? "(await " : y->delegate ? (inAsync_ ? "(async-yield-each " : "(yield-each ") : inAsync_ ? "(async-yield " : "(yield ";
                return how + value(*y->argument) + ")";
            }
        }
        if (const auto* o = dynamic_cast<const ast::ObjectLit*>(&e)) return object(*o);
        if (const auto* a = dynamic_cast<const ast::ArrayLit*>(&e)) return array(*a);
        if (dynamic_cast<const ast::DestructuringAssign*>(&e)) throw NotWritten{"a pattern"};
        throw NotWritten{"an expression of another kind"};
    }

    bool consoleKept_;
    const std::set<std::string>& bound_;
    const std::set<std::string> around_;
    bool usesThis_ = false;
    std::vector<std::string>* functions_ = nullptr;  // of a whole script
    Which which_;                                    // of one that is compiled
    bool strict_ = false;
    bool usesArguments_ = false;
    bool inAsync_ = false;
};

std::string target(const il::BlockTarget& t) {
    std::string out = "(" + std::to_string(t.block);
    for (il::ValueId v : t.args) out += " " + std::to_string(v);
    return out + ")";
}

// (<op> <type> <type boxed> <result> #<number> <integer> <depth> <slot> <text> (<operands>) <target> <else target>)
// The text of an object literal is `object` and each of its keys after its length.
std::string instruction(const il::Module& module, const il::Instruction& i) {
    std::string op = il::opName(i.op);
    std::string says = i.keyIndex < module.keyConstants.size() ? text(module.keyConstants[i.keyIndex]) : "none";
    if (i.op == il::Op::Call) {
        const il::Function& callee = module.functions.at(i.calleeIndex);
        op = callee.isExternal ? "call.external" : "call.direct";
        says = text(callee.name);
    } else if (i.op == il::Op::ObjectLiteral) {
        std::string made = "object";
        for (const uint32_t k : module.objectLiterals.at(static_cast<size_t>(i.immI32)).keys) {
            const std::string& key = module.keyConstants.at(k);
            made += " " + std::to_string(key.size()) + ":" + key;
        }
        says = text(made);
    }
    // Of a function by its name, which it is, and which of its operands are no arguments (1 its scope, 2 its `this`).
    uint32_t depth = i.envDepth, slot = i.envIndex;
    if (op == "call.direct" || i.op == il::Op::FunctionRef) {
        const il::Function& callee = module.functions.at(i.calleeIndex);
        depth = (callee.needsEnv ? 1u : 0u) + (callee.needsThis ? 2u : 0u) + (callee.needsArguments || callee.hasRestParam ? 4u : 0u);
        slot = i.calleeIndex;
    } else if (i.op == il::Op::CreateFunction) {
        slot = i.calleeIndex;
    }
    // Of a call with a scope, how many records out from it the one is that the function has.
    const int64_t integer = op != "call.direct" ? int64_t{i.immI32} : i.callEnvHops == il::Instruction::kNoEnvHops ? 0 : int64_t{i.callEnvHops};
    std::string out = "(" + op + " " + il::typeName(i.type) + " " + il::typeName(i.boxType) + " " +
                      (i.result == il::kNoValue ? "none" : std::to_string(i.result)) + " " + bits(i.immF64) + " " +
                      std::to_string(integer) + " " + std::to_string(depth) + " " + std::to_string(slot) + " " + says + " (";
    for (il::ValueId v : i.operands) out += std::to_string(v) + " ";
    out += ")";
    if (i.op == il::Op::Jump) out += " " + target(i.target) + " none";
    else if (i.op == il::Op::Branch) out += " " + target(i.target) + " " + target(i.elseTarget);
    else out += " none none";
    return out + ")";
}

// (<`scope` if its first parameter is that, else `none`> <`this` if the next is that, else `none`> <how many parameters> <how many values> (<block> ...)),
// a block (<handler> (<parameters>) (<instruction> ...))
std::string compiled(const il::Module& module, const il::Function& fn) {
    if (fn.needsArguments) throw NotWritten{"a compiled function given its `arguments`"};
    std::string out = std::string(fn.needsEnv ? "(scope " : "(none ") + (fn.needsThis ? "this " : "none ") + std::to_string(fn.params.size()) + " " + std::to_string(fn.valueCount) + " (";
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        const il::Block& block = fn.blocks[b];
        if (block.id != b) throw NotWritten{"blocks out of order"};
        out += "\n  (" + (block.handler == il::kNoBlock ? std::string("none") : std::to_string(block.handler)) + " (";
        for (const il::BlockParam& p : block.params) out += std::to_string(p.id) + " ";
        out += ") (";
        for (const il::Instruction& i : block.instructions) out += "\n    " + instruction(module, i);
        out += "))";
    }
    return out + "))";
}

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
        out += "\n  (" + text(name) + (use.initialized ? " unasked " : " asked ") + (use.fixed ? "fixed " : "moves ") + (use.constant ? "constant " : "none ") + (use.number ? bits(*use.number) : "none") + " (" + places[name] + "))";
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
        if (script->hasOpenNames) throw NotWritten{"`with` or `eval`"};
        // Names are the global object's here, `NaN` too.
        const std::set<std::string> bound{"NaN", "Infinity"};
        return "(script" + head + Source(false, bound, {}).script(*script) + ")\n";
    } catch (const NotWritten& n) {
        return "(unwritten" + head + text(n.why) + ")\n";
    }
}

// How many slots the module's record has, none if there is no such record.
static uint32_t slotsOfModule(const il::Module& module) {
    for (const il::Function& fn : module.functions) {
        if (!fn.isEntryPoint) continue;
        std::map<il::ValueId, uint32_t> records;
        for (const il::Block& b : fn.blocks) {
            for (const il::Instruction& i : b.instructions) {
                if (i.op == il::Op::EnvCreate) records[i.result] = static_cast<uint32_t>(i.immI32);
                if (i.op == il::Op::ModuleEnvSet) return records[i.operands.at(0)];
            }
        }
    }
    return 0;
}

std::string exportFunctions(const ast::Module& source, const il::Module& lowered) {
    const std::optional<il::Module> back = withLoopsBack(lowered);
    js_compare::Program program(source, back ? *back : lowered);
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
        if (!own.empty() && program.of(*f).needs.uses.contains(own)) throw NotWritten{"a function that uses the name it has in itself"};
        return *f;
    };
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
        for (const auto& [made, at] : needs[index]->unmade) maker.at(made) = std::to_string(index);
    }
    for (uint32_t index = 0; index < lowered.functions.size(); ++index) {
        if (!needs[index]) continue;
        const il::Function& fn = lowered.functions[index];
        std::string unmade = "(";
        for (const auto& [made, at] : needs[index]->unmade) {
            unmade += "(" + std::to_string(made) + " " + std::to_string(at.first) + " " + std::to_string(at.second) + ")";
        }
        const std::string head = std::to_string(index) + " " + (fn.isEntryPoint ? "top" : maker[index]) + " " +
                                 text(fn.isEntryPoint ? "the top level" : fn.displayName.empty() ? fn.name : fn.displayName);
        const std::string tail = "\n " + outside(*needs[index]) + "\n " + unmade + "))\n";
        try {
            Source writes(facts.consoleKept && !facts.bound.contains("console"), facts.bound, {});
            std::string its;
            js_il_detail::JsFunction js;
            const std::vector<ast::Param> none;
            if (fn.isEntryPoint) {
                if (!source.scriptStrictness.empty()) throw NotWritten{"scripts of more than one kind"};
                if (fn.coroKind != il::Function::kNotCoroutine) throw NotWritten{"a top level that awaits"};
                js.params = &none;
                js.body = &source.body;
                its = writes.function(js, source.strict, false, which);
            } else {
                const ast::Node* node = program.nodeOf(index);
                if (dynamic_cast<const ast::ClassDecl*>(node) || dynamic_cast<const ast::ClassExpr*>(node)) throw NotWritten{"a class's constructor"};
                const auto* declared = dynamic_cast<const ast::FunctionDecl*>(node);
                const auto* made = dynamic_cast<const ast::FunctionExpr*>(node);
                if (!declared && !made) throw NotWritten{"no one function of the source"};
                js.params = declared ? &declared->params : &made->params;
                js.body = declared ? &declared->body : &made->body;
                js.isAsync = declared ? declared->isAsync : made->isAsync;
                js.isGenerator = declared ? declared->isGenerator : made->isGenerator;
                its = writes.function(js, declared ? declared->strict : made->strict, made && made->isArrow, which);
            }
            out += "(function " + head + "\n " + its + "\n " + compiled(lowered, fn) + tail;
        } catch (const NotWritten& n) {
            out += "(skipped " + head + " " + text(n.why) + tail;
        }
    }
    return out;
}

}  // namespace bronze::check
