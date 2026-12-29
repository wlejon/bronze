#pragma once

// The steps of a class: making it (15.7.14), what `new` and `super()` do before
// a constructor's own code goes on (7.3.34 InitializeInstanceElements), private
// names, and what a derived constructor's return is held to (10.2.2).
//
// What the standard keeps in internal slots of the class (its private names,
// the functions of its private methods, the keys of its computed fields, the
// home objects `super` starts from) is in bindings here, of the scope of the
// class and with names no source can spell.

#include "check/js_steps_iterating.h"

#include <string>
#include <utility>
#include <vector>

namespace bronze::check::js_steps {

class Defining : protected Iterating {
protected:
    using Elements = std::vector<ast::ClassMethod>;

    Defining(Steps& out, const Source& source) : Iterating(out, source.isAsync, source.isGenerator), classes_(source.classes) {}
    ~Defining() = default;

    virtual Reg closure(const ast::Node& function, const std::string& name) = 0;

    // 15.7.14 ClassDefinitionEvaluation. `shown` is its `name`, or that is the key `named`.
    Reg defined(const ast::Node& cls, const std::string& shown, Reg named = kNone) {
        if (const auto* d = dynamic_cast<const ast::ClassDecl*>(&cls)) {
            return defined(cls, d->name, d->superClass.get(), d->superName, d->homeSuffix, d->methods, shown, named);
        }
        const auto& c = dynamic_cast<const ast::ClassExpr&>(cls);
        return defined(cls, c.name, c.superClass.get(), c.superName, c.homeSuffix, c.methods, shown, named);
    }
    // 8.4.5 with a name that is a key there is only now.
    Reg namedBy(const ast::Expr& e, Reg key) {
        if (isAnonymousClass(e)) return defined(e, {}, key);
        const Reg v = value(e);
        const auto* f = dynamic_cast<const ast::FunctionExpr*>(&e);
        if (f && f->name.empty()) perform("name function", {v, key});
        return v;
    }
    static bool isAnonymousClass(const ast::Expr& e) {
        const auto* c = dynamic_cast<const ast::ClassExpr*>(&e);
        return c && c->name.empty();
    }

    // What an object gets of the class whose constructor this is.
    void instanceElements(Reg self) {
        const Reg was = std::exchange(scope_, out_.scope);
        const Elements& elements = *classes_.back();
        brands(elements, self, false);
        for (size_t at = 0; at < elements.size(); ++at) {
            if (elements[at].isField && !elements[at].isStatic) field(elements, at, self);
        }
        scope_ = was;
    }

    // 10.2.2 steps 10 to 13, of a derived constructor that completes with `v`.
    // It is outside of the constructor's code: no handler there sees it throw.
    void returnFromDerived(Reg v) {
        handler_ = kNone;
        thrown_ = kNone;
        Place noObject;
        const Reg kind = perform("typeof", {v});
        const At isObject = test(perform("===", {kind, string("object")}));
        const At isNull = test(give(Do::IsNullish, {v}));
        go(noObject);
        otherwise(isNull);
        give2(Do::Return, {v});
        otherwise(isObject);
        const At isFunction = test(perform("===", {kind, string("function")}));
        give2(Do::Return, {v});
        otherwise(isFunction);
        here(noObject);
        const At isNothing = test(perform("===", {v, literal(Literal::Undefined)}));
        give2(Do::Return, {give(Do::Read, {scope_}, "this")});
        otherwise(isNothing);
        give2(Do::Throw, {perform("type error", {string("derived return")})});
    }

    // -- private names (6.2.12) ------------------------------------------------------
    Reg hidden(const std::string& name) { return give(Do::Read, {scope_}, name); }
    Reg readPrivate(const std::string& name, Reg of) {
        const Private p = privateNamed(name);
        const Reg got = perform("private get", {hidden(name), of});
        if (p.kind != Private::Accessor) return got;
        if (!p.getter) return misuse(name, 1);
        return perform("call", {got, of});
    }
    void writePrivate(const std::string& name, Reg of, Reg v) {
        const Private p = privateNamed(name);
        if (p.kind == Private::Field) {
            perform("private set", {hidden(name), of, v});
            return;
        }
        const Reg got = perform("private get", {hidden(p.kind == Private::Method ? name : setterOf(name)), of});
        if (p.kind == Private::Method) misuse(name, 0);
        else if (!p.setter) misuse(name, 2);
        else perform("call", {got, of, v});
    }

private:
    struct Private {
        enum { Field, Method, Accessor } kind = Field;
        bool isStatic = false, getter = false, setter = false;
        std::string name;
    };
    // The private names a class declares, each once, in the order they come.
    static std::vector<Private> privatesOf(const Elements& elements) {
        std::vector<Private> all;
        for (const ast::ClassMethod& m : elements) {
            if (!m.isPrivate()) continue;
            auto at = std::find_if(all.begin(), all.end(), [&](const Private& p) { return p.name == m.name; });
            if (at == all.end()) {
                all.push_back({});
                at = std::prev(all.end());
                at->name = m.name;
            }
            at->isStatic = m.isStatic;
            at->kind = m.isField ? Private::Field : m.accessor == ast::AccessorKind::None ? Private::Method : Private::Accessor;
            at->getter |= m.accessor == ast::AccessorKind::Getter;
            at->setter |= m.accessor == ast::AccessorKind::Setter;
        }
        return all;
    }
    // The one a name is here: of the innermost class that declares it.
    Private privateNamed(const std::string& name) const {
        for (size_t i = classes_.size(); i-- > 0;) {
            for (Private& p : privatesOf(*classes_[i])) {
                if (p.name == name) return std::move(p);
            }
        }
        throw Unsupported{"a private name no class around declares"};
    }
    // An accessor is two elements here, one for each half, and an object has both
    // whichever the class has: that is what tells whether it has the name.
    static std::string setterOf(const std::string& name) { return name + "\x01set"; }
    static std::string functionOf(const std::string& name) { return name + "\x01" "fn"; }
    static std::string setterFunctionOf(const std::string& name) { return name + "\x01setfn"; }
    Reg misuse(const std::string& name, double how) {
        give2(Do::Throw, {perform("type error", {string(name), literal(Literal::Number, {}, how)})});
        return literal(Literal::Undefined);
    }

    // The binding of a computed field's key; none for a key that is a literal.
    static std::string keyOf(const Elements& elements, size_t at) {
        const ast::ClassMethod& m = elements[at];
        if (!m.isField || m.isPrivate() || !m.keyExpr) return {};
        if (dynamic_cast<const ast::StringLit*>(m.keyExpr.get()) || dynamic_cast<const ast::NumberLit*>(m.keyExpr.get())) return {};
        return std::to_string(at) + "\x01key";
    }

    // The private methods and accessors come before any field (7.3.34 step 1).
    void brands(const Elements& elements, Reg to, bool ofClass) {
        for (const Private& p : privatesOf(elements)) {
            if (p.isStatic != ofClass || p.kind == Private::Field) continue;
            const auto add = [&](const std::string& name, bool has, const std::string& function) {
                perform("private add", {hidden(name), to, has ? hidden(function) : literal(Literal::Undefined)});
            };
            add(p.name, p.kind == Private::Method || p.getter, functionOf(p.name));
            if (p.kind == Private::Accessor) add(setterOf(p.name), p.setter, setterFunctionOf(p.name));
        }
    }

    // 7.3.33 DefineField. The initializer is a method: it has a `this`, and
    // the scope of the class around it, not the constructor's.
    void field(const Elements& elements, size_t at, Reg to) {
        const ast::ClassMethod& m = elements[at];
        const std::string keeps = keyOf(elements, at);
        const Reg key = m.isPrivate() ? kNone : !keeps.empty() ? hidden(keeps) : m.keyExpr ? value(*m.keyExpr) : string(m.name);
        Reg v = kNone;
        if (m.init) {
            const Reg was = scope_;
            scope_ = record({"this"}, {true});
            initialize("this", to);
            v = m.keyExpr ? namedBy(*m.init, key) : named(*m.init, m.name);
            scope_ = was;
        } else {
            v = literal(Literal::Undefined);
        }
        if (m.isPrivate()) perform("private add", {hidden(m.name), to, v});
        else perform("define", {to, key, v});
    }

    Reg defined(const ast::Node& cls, const std::string& name, const ast::Expr* superClass, const std::string& superName,
                const std::string& homeSuffix, const Elements& elements, const std::string& shown, Reg nameKey) {
        const Reg outer = scope_;
        const bool wasStrict = std::exchange(strict_, true);  // all of it (11.2.2)
        if (!name.empty()) scope_ = record({name}, {true});
        const Reg ofName = scope_;
        // The heritage sees the name, which has no value yet, and none of the private names.
        Reg base = kNone;
        if (superClass) base = value(*superClass);
        else if (!superName.empty()) base = give(Do::Read, {scope_}, superName);

        std::vector<std::string> names;
        for (size_t at = 0; at < elements.size(); ++at) {
            if (std::string key = keyOf(elements, at); !key.empty()) names.push_back(std::move(key));
        }
        if (!homeSuffix.empty()) {
            names.push_back(ast::kClassCtorBinding + homeSuffix);
            names.push_back(ast::kClassProtoBinding + homeSuffix);
        }
        std::vector<std::string> tables;
        for (const Private& p : privatesOf(elements)) {
            tables.push_back(p.name);
            if (p.kind == Private::Accessor) tables.push_back(setterOf(p.name));
            if (p.kind == Private::Method || p.getter) names.push_back(functionOf(p.name));
            if (p.setter) names.push_back(setterFunctionOf(p.name));
        }
        if (!names.empty() || !tables.empty()) {
            std::vector<std::string> all = names;
            all.insert(all.end(), tables.begin(), tables.end());
            const size_t count = all.size();
            scope_ = record(std::move(all), std::vector<bool>(count, true));
            // Nothing asks for one of these before it is set.
            for (const std::string& n : names) initialize(n, literal(Literal::Undefined));
            for (const std::string& n : tables) initialize(n, perform("object of a private name", {}));
        }

        const Reg made = closure(cls, shown);
        if (base != kNone) perform("extend class", {made, base});
        if (nameKey != kNone) perform("name function", {made, nameKey});
        const Reg prototype = perform("get", {made, string("prototype")});
        if (!homeSuffix.empty()) {
            initialize(ast::kClassCtorBinding + homeSuffix, made);
            initialize(ast::kClassProtoBinding + homeSuffix, prototype);
        }
        classes_.push_back(&elements);
        for (size_t at = 0; at < elements.size(); ++at) {
            const ast::ClassMethod& m = elements[at];
            if (const std::string key = keyOf(elements, at); !key.empty()) {
                initialize(key, perform("to property key", {literal(Literal::Undefined), value(*m.keyExpr)}));
            }
            if (m.isConstructor || m.isField || m.isStaticBlock) continue;
            if (m.isPrivate()) {
                // No code can ask such a function for its name.
                initialize(m.accessor == ast::AccessorKind::Setter ? setterFunctionOf(m.name) : functionOf(m.name), closure(*m.fn, m.name));
                continue;
            }
            const Reg home = m.isStatic ? made : prototype;
            const auto* text = dynamic_cast<const ast::StringLit*>(m.keyExpr.get());
            const bool isKnown = !m.keyExpr || text;
            const std::string named = text ? text->value : m.name;
            const Reg key = m.keyExpr ? value(*m.keyExpr) : string(m.name);
            if (m.accessor == ast::AccessorKind::None) {
                perform("define method", {home, key, closure(*m.fn, isKnown ? named : kUnnamed)});
                continue;
            }
            const bool gets = m.accessor == ast::AccessorKind::Getter;
            const Reg fn = closure(*m.fn, isKnown ? (gets ? "get " : "set ") + named : kUnnamed);
            const Reg none = literal(Literal::Undefined);
            perform("define accessor", {home, key, gets ? fn : none, gets ? none : fn});
        }
        if (!name.empty()) give2Text(Do::Initialize, {ofName, made}, name);
        brands(elements, made, true);
        for (size_t at = 0; at < elements.size(); ++at) {
            const ast::ClassMethod& m = elements[at];
            if (m.isStaticBlock) perform("call", {closure(*m.fn, {}), made});
            else if (m.isField && m.isStatic) field(elements, at, made);
        }
        classes_.pop_back();
        scope_ = outer;
        strict_ = wasStrict;
        return made;
    }

    // The elements of each class the code is in, the innermost last.
    std::vector<const Elements*> classes_;

protected:
    bool strict_ = false;
    // What a function is made with that gets its name with its key.
    static inline const std::string kUnnamed = "?";
};

}  // namespace bronze::check::js_steps
