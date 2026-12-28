// Decorators, auto-accessors and assigned class fields, each rewritten into
// classes bronze already compiles.
//
// A decorated class `@d class C { @m f() {} }` becomes an arrow called on the
// spot. In it the decorators and the computed keys are evaluated in source
// order, ahead of the class; a static block written in front of the class's
// own static elements applies them; and the binding `C` the class body sees is
// the arrow's, so that it names what a class decorator returned. The work of
// applying is JavaScript, in the module `bronze:decorators`
// (src/modules/decorator_runtime.cpp). Names holding a dot are ones no source
// can spell.
//
//     let C = (() => {
//         let C;
//         const dec.r = dec.standard([d], "C");
//         dec.r.member(0, "method", false, [m], "f");
//         C = class { static { C = dec.r.apply(this); } f() {} };
//         return dec.r.finish();
//     })();
//
// TypeScript's legacy decorators run after the class instead, one
// `dec.decorate([...], C.prototype, "f", false)` per member.

#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "parse/parser.h"
#include "parse/parser_ts_rewrite.h"

namespace bronze {

using namespace ast;
using namespace ts_rewrite;

namespace {

constexpr const char* kRun = "dec.r";

template <class... E>
std::vector<ExprPtr> exprs(E&&... e) {
    std::vector<ExprPtr> out;
    out.reserve(sizeof...(e));
    (out.push_back(std::forward<E>(e)), ...);
    return out;
}

ExprPtr call(ExprPtr callee, std::vector<ExprPtr> args, Span span) {
    auto c = std::make_unique<Call>();
    c->span = span;
    c->callee = std::move(callee);
    c->args = std::move(args);
    return c;
}

// `dec.r.<method>(…)`.
ExprPtr runCall(const char* method, std::vector<ExprPtr> args, Span span) {
    return call(makeMember(makeIdent(kRun, span), method, span), std::move(args), span);
}

ExprPtr self(Span span) {
    auto t = std::make_unique<ThisExpr>();
    t->span = span;
    return t;
}

ExprPtr undefinedLit(Span span) {
    auto u = std::make_unique<UndefinedLit>();
    u->span = span;
    return u;
}

ExprPtr boolean(bool value, Span span) {
    auto b = std::make_unique<BoolLit>();
    b->span = span;
    b->value = value;
    return b;
}

ExprPtr array(std::vector<ExprPtr> elements, Span span) {
    auto a = std::make_unique<ArrayLit>();
    a->span = span;
    a->elements = std::move(elements);
    return a;
}

ExprPtr assign(ExprPtr target, ExprPtr value, Span span) {
    return makeBinary(BinaryOp::Assign, std::move(target), std::move(value), span);
}

StmtPtr variable(const std::string& name, ExprPtr init, bool isConst, Span span) {
    auto v = std::make_unique<VarDecl>();
    v->span = span;
    v->isConst = isConst;
    v->name = name;
    v->init = std::move(init);
    return v;
}

StmtPtr returned(ExprPtr value, Span span) {
    auto r = std::make_unique<ReturnStmt>();
    r->span = span;
    r->value = std::move(value);
    return r;
}

std::unique_ptr<FunctionExpr> function(FunctionKind kind, const std::string& name,
                                       std::vector<std::string> params,
                                       std::vector<StmtPtr> body, Span span) {
    auto fn = std::make_unique<FunctionExpr>();
    fn->span = span;
    fn->name = name;
    fn->kind = kind;
    fn->isArrow = kind == FunctionKind::Arrow;
    fn->strict = true;
    for (auto& p : params) {
        Param param;
        param.name = std::move(p);
        param.span = span;
        fn->params.push_back(std::move(param));
    }
    fn->body = std::move(body);
    return fn;
}

ExprPtr arrow(std::vector<std::string> params, ExprPtr result, Span span) {
    std::vector<StmtPtr> body;
    body.push_back(returned(std::move(result), span));
    return function(FunctionKind::Arrow, "", std::move(params), std::move(body), span);
}

ExprPtr privateMember(ExprPtr object, const std::string& name, Span span) {
    auto m = std::make_unique<MemberAccess>();
    m->span = span;
    m->object = std::move(object);
    m->property = name;
    m->isPrivate = true;
    return m;
}

ObjectProp property(const char* key, ExprPtr value) {
    ObjectProp p;
    p.key = key;
    p.value = std::move(value);
    return p;
}

ClassMethod fieldMember(const std::string& name, bool isStatic, ExprPtr init) {
    ClassMethod m;
    m.name = name;
    m.isStatic = isStatic;
    m.isField = true;
    m.init = std::move(init);
    return m;
}

ClassMethod staticBlock(const std::string& className, std::vector<StmtPtr> body, Span span) {
    ClassMethod m;
    m.isStatic = true;
    m.isStaticBlock = true;
    m.fn = function(FunctionKind::Method,
                    (className.empty() ? std::string("static") : className + ".static") +
                        ".decorators",
                    {}, std::move(body), span);
    return m;
}

const char* kindOf(const ClassMethod& m, bool isAccessor) {
    if (isAccessor) return "accessor";
    if (m.isField) return "field";
    if (m.accessor == AccessorKind::Getter) return "getter";
    if (m.accessor == AccessorKind::Setter) return "setter";
    return "method";
}

// `{ has: o => #x in o, get: o => o.#x, set: (o, v) => { o.#x = v } }`, the
// context's `access` for a private element, which only class code can write.
ExprPtr privateAccess(const std::string& name, bool readable, bool writable, Span span) {
    auto obj = std::make_unique<ObjectLit>();
    obj->span = span;
    obj->props.push_back(property(
        "has",
        arrow({"o"}, makeBinary(BinaryOp::In, makeIdent(name, span), makeIdent("o", span), span),
              span)));
    if (readable) {
        obj->props.push_back(
            property("get", arrow({"o"}, privateMember(makeIdent("o", span), name, span), span)));
    }
    if (writable) {
        obj->props.push_back(property(
            "set", arrow({"o", "v"},
                         assign(privateMember(makeIdent("o", span), name, span),
                                makeIdent("v", span), span),
                         span)));
    }
    return obj;
}

// What `design:type` records for an annotation: the constructor the type has
// at run time, `undefined` for the empty types, and `Object` for the rest. A
// leading '=' marks a name the program declares.
std::string metadataType(const TypeNodePtr& type) {
    if (!type) return "Object";
    switch (type->kind) {
        case TypeNodeKind::Keyword:
            if (type->name == "string" || type->name == "str") return "String";
            if (type->name == "number" || type->name == "f64" || type->name == "i32") {
                return "Number";
            }
            if (type->name == "boolean" || type->name == "bool") return "Boolean";
            if (type->name == "bigint") return "BigInt";
            if (type->name == "symbol") return "Symbol";
            if (type->name == "void" || type->name == "undefined" || type->name == "null" ||
                type->name == "never") {
                return "undefined";
            }
            return "Object";
        case TypeNodeKind::Literal:
            switch (type->literal) {
                case TypeLiteralKind::String: return "String";
                case TypeLiteralKind::Number: return "Number";
                case TypeLiteralKind::BigInt: return "BigInt";
                case TypeLiteralKind::Boolean: return "Boolean";
            }
            return "Object";
        case TypeNodeKind::TemplateLiteral: return "String";
        case TypeNodeKind::Array:
        case TypeNodeKind::Tuple: return "Array";
        case TypeNodeKind::Function: return "Function";
        case TypeNodeKind::Predicate: return "Boolean";
        case TypeNodeKind::Parenthesized: return metadataType(type->types[0]);
        case TypeNodeKind::Reference: return "=" + type->name;
        case TypeNodeKind::Union: {
            std::string found;
            for (const auto& member : type->types) {
                const std::string one = metadataType(member);
                if (one == "undefined") continue;
                if (!found.empty() && found != one) return "Object";
                found = one;
            }
            return found.empty() ? "undefined" : found;
        }
        default: return "Object";
    }
}

ExprPtr metadataTypeExpr(const TypeNodePtr& type, Span span) {
    const std::string name = metadataType(type);
    if (name == "undefined") return undefinedLit(span);
    if (name[0] != '=') return makeIdent(name, span);
    size_t dot = name.find('.');
    ExprPtr ref = makeIdent(name.substr(1, dot == std::string::npos ? dot : dot - 1), span);
    while (dot != std::string::npos) {
        const size_t next = name.find('.', dot + 1);
        ref = makeMember(std::move(ref),
                         name.substr(dot + 1, next == std::string::npos ? next : next - dot - 1),
                         span);
        dot = next;
    }
    // Read inside an arrow: the name may be an interface, which is nothing at
    // run time, or a class still in its dead zone.
    return call(makeIdent("dec.typeOf", span), exprs(arrow({}, std::move(ref), span)), span);
}

ExprPtr metadataTypes(const std::vector<Param>& params, Span span) {
    std::vector<ExprPtr> types;
    for (const auto& p : params) types.push_back(metadataTypeExpr(p.typeAnnotation, span));
    return array(std::move(types), span);
}

}  // namespace

// `@a.b.c`, `@a.b(args)` or `@(expr)`, as many as stand here. TypeScript's
// legacy form admits any call and member chain.
bool Parser::parseDecorators(std::vector<ExprPtr>& out) {
    // They are evaluated in the arrow the class becomes, where neither
    // operator could reach the function around it.
    FunctionScope scope(*this, FunctionForm::Arrow, /*generator=*/false, /*async=*/false);
    while (check(TokenKind::At)) {
        advance();
        ExprPtr expr;
        if (check(TokenKind::LParen)) {
            expr = parsePrimary();
        } else {
            const Token* name = expect(TokenKind::Identifier, "a decorator after '@'");
            if (!name) return false;
            expr = makeIdent(std::string(name->text), name->span);
        }
        if (!expr) return false;
        bool called = false;
        for (;;) {
            if (check(TokenKind::Dot) && (!called || options_.legacyDecorators)) {
                if (!parseMemberLink(expr)) return false;
                continue;
            }
            if (typescript_ && check(TokenKind::Less)) tryConsumeTypeArgsForCall();
            if (!check(TokenKind::LParen) || (called && !options_.legacyDecorators)) break;
            advance();
            auto c = std::make_unique<Call>();
            c->span.begin = expr->span.begin;
            c->span.file = expr->span.file;
            c->callee = std::move(expr);
            if (!parseArgumentList(c->args)) return false;
            c->span.end = previous().span.end;
            expr = std::move(c);
            called = true;
        }
        out.push_back(std::move(expr));
    }
    return true;
}

bool Parser::parseClassDecorators(bool allowExport) {
    const Span at = peek().span;
    std::vector<ExprPtr> decorators;
    if (!parseDecorators(decorators)) return false;
    size_t ahead = 0;
    if (allowExport && check(TokenKind::KwExport)) {
        ahead = peek(1).kind == TokenKind::KwDefault ? 2 : 1;
    }
    const Token& next = peek(ahead);
    const bool isClass = next.kind == TokenKind::KwClass ||
                         (typescript_ && next.kind == TokenKind::Identifier &&
                          next.text == "abstract" && peek(ahead + 1).kind == TokenKind::KwClass);
    if (!isClass) {
        diags_.error(at, "decorators may only stand before a class or a class member");
        return false;
    }
    pendingClassDecorators_ = std::move(decorators);
    return true;
}

// Moves the member's computed key into a constant evaluated once, ahead of the
// class, and returns the key as an expression that may be used again.
ExprPtr Parser::memberKey(ClassMethod& m, size_t index, ClassExtras& extras, Span span) {
    if (!m.keyExpr) return makeString(m.name, span);
    const std::string name = "dec.key" + std::to_string(index);
    extras.before.push_back(variable(
        name, call(runtimeHelper("toKey", span), exprs(std::move(m.keyExpr)), span), true, span));
    m.keyExpr = makeIdent(name, span);
    return makeIdent(name, span);
}

ExprPtr Parser::runtimeHelper(const char* name, Span span) {
    if (decoratorHelpers_.empty()) decoratorSpan_ = span;
    decoratorHelpers_.insert(name);
    return makeIdent(std::string("dec.") + name, span);
}

void Parser::insertDecoratorImport(Module& module) {
    if (decoratorHelpers_.empty()) return;
    auto decl = std::make_unique<ImportDecl>();
    decl->span = decoratorSpan_;
    decl->specifier = "bronze:decorators";
    decl->specifierSpan = decoratorSpan_;
    for (const auto& name : decoratorHelpers_) {
        ImportSpecifier spec;
        spec.imported = name;
        spec.local = "dec." + name;
        spec.span = decoratorSpan_;
        decl->specifiers.push_back(std::move(spec));
    }
    module.body.insert(module.body.begin(), std::move(decl));
}

// `accessor x = 1`: private storage and a getter and setter over it. The
// storage takes the member's place, the pair goes after it. `index` names the
// storage and numbers the element for the run.
static void splitAccessor(std::vector<ClassMethod>& out, ClassMethod m, size_t index,
                          const std::string& className, Span span) {
    const std::string storage = "#accessor." + std::to_string(index);
    const std::string prefix = className.empty() ? "" : className + ".";
    const std::string shown = m.name.empty() ? "computed" : m.name;

    ClassMethod getter;
    getter.name = m.name;
    getter.isStatic = m.isStatic;
    getter.accessor = AccessorKind::Getter;
    std::vector<StmtPtr> read;
    read.push_back(returned(privateMember(self(span), storage, span), span));
    getter.fn = function(FunctionKind::Accessor, prefix + "get." + shown, {}, std::move(read), span);

    ClassMethod setter;
    setter.name = m.name;
    setter.isStatic = m.isStatic;
    setter.accessor = AccessorKind::Setter;
    std::vector<StmtPtr> write;
    write.push_back(makeExprStmt(
        assign(privateMember(self(span), storage, span), makeIdent("value", span), span), span));
    setter.fn = function(FunctionKind::Accessor, prefix + "set." + shown, {"value"},
                         std::move(write), span);

    if (m.keyExpr) {
        // memberKey has left an identifier here, which may stand twice.
        const auto& key = static_cast<const Ident&>(*m.keyExpr);
        getter.keyExpr = makeIdent(key.name, span);
        setter.keyExpr = makeIdent(key.name, span);
    }
    out.push_back(fieldMember(storage, m.isStatic, std::move(m.init)));
    out.push_back(std::move(getter));
    out.push_back(std::move(setter));
}

// The class body's decorated members and auto-accessors, before the
// constructor is synthesized. Fills `extras.before` with what runs ahead of
// the class and `extras.after` with what the legacy form runs behind it.
bool Parser::lowerClassElements(const std::string& className, std::vector<ClassMethod>& methods,
                                ClassExtras& extras, Span span) {
    bool decorated = !extras.decorators.empty() || !extras.ctorParams.empty();
    for (const auto& e : extras.members) {
        const ClassMethod& m = methods[e.index];
        if (!e.decorators.empty() || !e.params.empty()) {
            if (m.isConstructor || m.isStaticBlock) {
                diags_.error(e.span, m.isConstructor ? "a constructor may not be decorated"
                                                     : "a static block may not be decorated");
                return false;
            }
            decorated = true;
        }
        if (e.isAccessor && !m.isField) {
            diags_.error(e.span, "'accessor' may only precede a field");
            return false;
        }
        if (e.isAccessor && m.keyExpr) decorated = true;
    }
    extras.wrap = decorated;
    if (extras.members.empty() && !decorated) return true;
    return options_.legacyDecorators ? lowerLegacyElements(className, methods, extras, span)
                                     : lowerStandardElements(className, methods, extras, span);
}

bool Parser::lowerStandardElements(const std::string& className, std::vector<ClassMethod>& methods,
                                   ClassExtras& extras, Span span) {
    std::vector<ClassMethod> out;
    std::vector<StmtPtr> block;
    bool startInstance = false;
    size_t next = 0;
    for (size_t i = 0; i < methods.size(); ++i) {
        ClassMethod& m = methods[i];
        if (next >= extras.members.size() || extras.members[next].index != i) {
            out.push_back(std::move(m));
            continue;
        }
        MemberExtras& e = extras.members[next++];
        const Span at = e.span;
        const double number = static_cast<double>(i);
        const bool isPrivate = m.isPrivate();
        if (e.decorators.empty()) {
            // An auto-accessor nothing decorates.
            if (m.keyExpr) memberKey(m, i, extras, at);
            splitAccessor(out, std::move(m), i, className, at);
            continue;
        }
        const char* kind = kindOf(m, e.isAccessor);
        ExprPtr key = memberKey(m, i, extras, at);
        extras.before.push_back(makeExprStmt(
            runCall("member",
                    exprs(makeNumber(number, at), makeString(kind, at), boolean(m.isStatic, at),
                          array(std::move(e.decorators), at), std::move(key),
                          boolean(isPrivate, at)),
                    at),
            at));

        const auto initialized = [&](ExprPtr init) {
            return runCall("init",
                           exprs(makeNumber(number, at), self(at),
                                 init ? std::move(init) : undefinedLit(at)),
                           at);
        };
        const bool isStatic = m.isStatic;
        if (m.isField) {
            m.init = initialized(std::move(m.init));
            const std::string name = m.name;
            if (e.isAccessor) {
                splitAccessor(out, std::move(m), i, className, at);
            } else {
                out.push_back(std::move(m));
            }
            // The initializers a decorator added run once the field exists: a
            // private field nothing can name is where that point is.
            out.push_back(fieldMember("#decorated." + std::to_string(i), isStatic,
                                      runCall("after", exprs(makeNumber(number, at), self(at)),
                                              at)));
            if (isPrivate && !e.isAccessor) {
                block.push_back(makeExprStmt(
                    runCall("private",
                            exprs(makeNumber(number, at), privateAccess(name, true, true, at)), at),
                    at));
            }
            if (!e.isAccessor) continue;
        } else {
            out.push_back(std::move(m));
        }
        if (!isStatic) startInstance = true;
        if (!isPrivate) continue;

        // A private method or accessor is no property that could be defined
        // again, so the class keeps an accessor that asks the run for the
        // function in force, and the source's own functions are handed over.
        auto desc = std::make_unique<ObjectLit>();
        desc->span = at;
        const size_t first = e.isAccessor ? out.size() - 3 : out.size() - 1;
        const size_t last = e.isAccessor ? out.size() - 1 : out.size();
        for (size_t k = first; k < last; ++k) {
            ClassMethod& member = out[k];
            if (member.isField) continue;
            const std::string name = member.name;
            const bool setter = member.accessor == AccessorKind::Setter;
            const char* slot = setter                                    ? "set"
                               : member.accessor == AccessorKind::Getter ? "get"
                                                                         : "value";
            auto original = std::move(member.fn);
            const std::string fnName = original->name;
            original->kind = FunctionKind::Method;
            desc->props.push_back(property(slot, std::move(original)));
            if (slot[0] == 'v') member.accessor = AccessorKind::Getter;
            ExprPtr current = runCall("current", exprs(makeNumber(number, at), makeString(slot, at)), at);
            std::vector<StmtPtr> body;
            if (slot[0] == 'v') {
                body.push_back(returned(std::move(current), at));
            } else if (setter) {
                body.push_back(makeExprStmt(
                    call(makeMember(std::move(current), "call", at),
                         exprs(self(at), makeIdent("value", at)), at),
                    at));
            } else {
                body.push_back(returned(
                    call(makeMember(std::move(current), "call", at), exprs(self(at)), at), at));
            }
            std::vector<std::string> params;
            if (setter) params.push_back("value");
            member.fn = function(FunctionKind::Accessor, fnName + ".decorated", std::move(params),
                                 std::move(body), at);
        }
        const std::string name = out[last - 1].name;
        const bool readable = kind[0] != 's';
        const bool writable = kind[0] == 's' || kind[0] == 'a';
        block.push_back(makeExprStmt(
            runCall("private",
                    exprs(makeNumber(number, at), privateAccess(name, readable, writable, at),
                          std::move(desc)),
                    at),
            at));
    }

    if (extras.wrap) {
        extras.before.insert(
            extras.before.begin(),
            variable(kRun,
                     call(runtimeHelper("standard", span),
                          exprs(array(std::move(extras.decorators), span),
                                className.empty() ? undefinedLit(span) : makeString(className, span)),
                          span),
                     true, span));
        ExprPtr applied = runCall("apply", exprs(self(span)), span);
        if (!className.empty()) {
            applied = assign(makeIdent(className, span), std::move(applied), span);
        }
        block.push_back(makeExprStmt(std::move(applied), span));
        out.insert(out.begin(), staticBlock(className, std::move(block), span));
        if (startInstance) {
            // What the methods' decorators added runs before any field.
            out.insert(out.begin(), fieldMember("#decorated.start", false,
                                                runCall("start", exprs(self(span)), span)));
        }
    }
    methods = std::move(out);
    return true;
}

bool Parser::lowerLegacyElements(const std::string& className, std::vector<ClassMethod>& methods,
                                 ClassExtras& extras, Span span) {
    const std::string binding = className.empty() ? "dec.class" : className;
    const auto metadata = [&](std::vector<ExprPtr>& list, const char* key, ExprPtr value, Span at) {
        list.push_back(call(runtimeHelper("metadata", at),
                            exprs(makeString(key, at), std::move(value)), at));
    };
    const auto parameters = [&](std::vector<ExprPtr>& list,
                                std::vector<std::pair<size_t, ExprPtr>>& params, Span at) {
        for (auto& [index, decorator] : params) {
            list.push_back(call(runtimeHelper("param", at),
                                exprs(makeNumber(static_cast<double>(index), at),
                                      std::move(decorator)),
                                at));
        }
    };

    std::vector<ClassMethod> out;
    std::vector<StmtPtr> onClass;  // static members, which run after the instance ones
    size_t next = 0;
    for (size_t i = 0; i < methods.size(); ++i) {
        ClassMethod& m = methods[i];
        if (next >= extras.members.size() || extras.members[next].index != i) {
            out.push_back(std::move(m));
            continue;
        }
        MemberExtras& e = extras.members[next++];
        const Span at = e.span;
        const bool decorated = !e.decorators.empty() || !e.params.empty();
        if (decorated && m.isPrivate()) {
            diags_.error(at, "experimentalDecorators: a private name may not be decorated");
            return false;
        }
        if (decorated) {
            std::vector<ExprPtr> list = std::move(e.decorators);
            parameters(list, e.params, at);
            if (options_.decoratorMetadata) {
                if (m.isField) {
                    metadata(list, "design:type", metadataTypeExpr(e.type, at), at);
                } else if (m.accessor == AccessorKind::None) {
                    metadata(list, "design:type", makeIdent("Function", at), at);
                    metadata(list, "design:paramtypes", metadataTypes(m.fn->params, at), at);
                    metadata(list, "design:returntype",
                             m.fn->returnType ? metadataTypeExpr(m.fn->returnType, at)
                                              : undefinedLit(at),
                             at);
                } else {
                    const TypeNodePtr type = m.accessor == AccessorKind::Getter
                                                 ? m.fn->returnType
                                                 : (m.fn->params.empty()
                                                        ? TypeNodePtr()
                                                        : m.fn->params[0].typeAnnotation);
                    metadata(list, "design:type", metadataTypeExpr(type, at), at);
                    metadata(list, "design:paramtypes", metadataTypes(m.fn->params, at), at);
                }
            }
            ExprPtr target = makeIdent(binding, at);
            if (!m.isStatic) target = makeMember(std::move(target), "prototype", at);
            ExprPtr key = memberKey(m, i, extras, at);
            auto& into = m.isStatic ? onClass : extras.after;
            into.push_back(makeExprStmt(
                call(runtimeHelper("decorate", at),
                     exprs(array(std::move(list), at), std::move(target), std::move(key),
                           boolean(m.isField && !e.isAccessor, at)),
                     at),
                at));
        }
        if (e.isAccessor) {
            if (m.keyExpr && !decorated) memberKey(m, i, extras, at);
            splitAccessor(out, std::move(m), i, className, at);
        } else {
            out.push_back(std::move(m));
        }
    }
    extras.after.insert(extras.after.end(), std::make_move_iterator(onClass.begin()),
                        std::make_move_iterator(onClass.end()));

    if (!extras.decorators.empty() || !extras.ctorParams.empty()) {
        std::vector<ExprPtr> list = std::move(extras.decorators);
        parameters(list, extras.ctorParams, span);
        if (options_.decoratorMetadata) {
            for (const auto& m : out) {
                if (m.isConstructor) {
                    metadata(list, "design:paramtypes", metadataTypes(m.fn->params, span), span);
                }
            }
        }
        extras.after.push_back(makeExprStmt(
            assign(makeIdent(binding, span),
                   call(runtimeHelper("decorateClass", span),
                        exprs(array(std::move(list), span), makeIdent(binding, span)), span),
                   span),
            span));
    }
    if (extras.wrap && !className.empty()) {
        // A static initializer that names the class runs before the assignment
        // the class expression is the value of.
        std::vector<StmtPtr> block;
        block.push_back(
            makeExprStmt(assign(makeIdent(className, span), self(span), span), span));
        out.insert(out.begin(), staticBlock(className, std::move(block), span));
    }
    methods = std::move(out);
    return true;
}

// The arrow around a decorated class (this file's head), called.
ExprPtr Parser::wrapDecoratedClass(std::unique_ptr<ClassExpr> cls, ClassExtras& extras) {
    const Span span = cls->span;
    const std::string className = cls->name;
    const std::string binding = className.empty() ? "dec.class" : className;
    // The body refers to the arrow's binding, not to a name of its own.
    cls->name.clear();

    std::vector<StmtPtr> body;
    body.push_back(variable(binding, nullptr, false, span));
    for (auto& s : extras.before) body.push_back(std::move(s));
    ExprPtr made = std::move(cls);
    if (className.empty()) {
        // As an operand of a comma the class stays anonymous, where assigned
        // directly it would be named after the binding.
        made = makeBinary(BinaryOp::Comma, makeNumber(0, span), std::move(made), span);
    }
    body.push_back(makeExprStmt(assign(makeIdent(binding, span), std::move(made), span), span));
    for (auto& s : extras.after) body.push_back(std::move(s));
    body.push_back(returned(options_.legacyDecorators ? makeIdent(binding, span)
                                                      : runCall("finish", {}, span),
                            span));
    return call(function(FunctionKind::Arrow, "", {}, std::move(body), span), {}, span);
}

// useDefineForClassFields off: the instance fields move into a private method
// the constructor calls where TypeScript would write their assignments, after
// super() and the parameter properties. A static field becomes an assignment
// in a static block. A field with a computed key stays a definition, its key
// being evaluated where the class is.
bool Parser::assignClassFields(const std::string& className, std::vector<ClassMethod>& methods,
                               Span span) {
    static constexpr const char* kFields = "#assigned.fields";
    std::vector<StmtPtr> assignments;
    std::vector<ClassMethod> out;
    for (auto& m : methods) {
        if (!m.isField || m.keyExpr || (m.isPrivate() && m.isStatic) ||
            m.name.find('.') != std::string::npos) {
            out.push_back(std::move(m));
            continue;
        }
        const Span at = m.init ? m.init->span : span;
        ExprPtr target = m.isPrivate() ? privateMember(self(at), m.name, at)
                                       : makeMember(self(at), m.name, at);
        StmtPtr stmt;
        if (m.init) stmt = makeExprStmt(assign(std::move(target), std::move(m.init), at), at);
        if (m.isStatic) {
            if (!stmt) continue;
            std::vector<StmtPtr> block;
            block.push_back(std::move(stmt));
            out.push_back(staticBlock(className + "." + m.name, std::move(block), at));
            continue;
        }
        if (stmt) assignments.push_back(std::move(stmt));
        // The private element itself still has to be added to the object.
        if (m.isPrivate()) out.push_back(std::move(m));
    }
    const bool any = !assignments.empty();
    if (any) {
        ClassMethod fields;
        fields.name = kFields;
        fields.fn = function(FunctionKind::Method,
                             (className.empty() ? std::string() : className + ".") + "fields", {},
                             std::move(assignments), span);
        out.push_back(std::move(fields));
    }
    methods = std::move(out);
    for (auto& m : methods) {
        if (m.isConstructor && m.fn) return insertParameterProperties(*m.fn, any ? kFields : "");
    }
    return true;
}

}  // namespace bronze
