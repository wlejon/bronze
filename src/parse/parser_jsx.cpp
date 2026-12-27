// JSX, the parser's half: an element becomes the call the configured runtime
// makes of it, built from ordinary nodes, so nothing after the parser knows
// JSX exists. Every node keeps the span of the source it came from, which is
// what an error and a stack trace point at.
//
// The automatic runtime's functions come from an import the source never
// wrote. Their local names hold a dot (`jsx.jsxs`), which no identifier can,
// so they never meet a binding of the file's.

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "parse/jsx_text.h"
#include "ast/ast.h"
#include "parse/parser.h"
#include "parse/parser_ts_rewrite.h"

namespace bronze {

using namespace ast;
using namespace ts_rewrite;

namespace {

ExprPtr makeTrue(Span span) {
    auto lit = std::make_unique<BoolLit>();
    lit->span = span;
    lit->value = true;
    return lit;
}

ExprPtr makeUndefined(Span span) {
    auto lit = std::make_unique<UndefinedLit>();
    lit->span = span;
    return lit;
}

ExprPtr makeCall(ExprPtr callee, std::vector<ExprPtr> args, Span span) {
    auto call = std::make_unique<Call>();
    call->span = span;
    call->callee = std::move(callee);
    call->args = std::move(args);
    return call;
}

ExprPtr makeArray(std::vector<ExprPtr> elements, Span span) {
    auto arr = std::make_unique<ArrayLit>();
    arr->span = span;
    arr->elements = std::move(elements);
    return arr;
}

ObjectProp makeProp(std::string key, ExprPtr value) {
    ObjectProp prop;
    prop.key = std::move(key);
    prop.value = std::move(value);
    return prop;
}

// `React.createElement`, `h`: a dotted factory name as an expression.
ExprPtr dottedName(const std::string& dotted, Span span) {
    size_t dot = dotted.find('.');
    ExprPtr out = makeIdent(dotted.substr(0, dot), span);
    while (dot != std::string::npos) {
        const size_t next = dotted.find('.', dot + 1);
        const size_t length = next == std::string::npos ? next : next - dot - 1;
        out = makeMember(std::move(out), dotted.substr(dot + 1, length), span);
        dot = next;
    }
    return out;
}

// `<div>`, `<my-tag>` and `<svg:rect>` name an element of the host; any other
// spelling is a reference to a component.
bool isIntrinsicTag(const std::string& name) {
    return (name[0] >= 'a' && name[0] <= 'z') || name.find('-') != std::string::npos;
}

}  // namespace

// The runtime's `name`, noting that the file has to import it.
ExprPtr Parser::jsxRuntimeRef(JsxRuntimeName which, Span span) {
    static constexpr const char* kNames[] = {"jsx.jsx", "jsx.jsxs", "jsx.Fragment", "jsx.jsxDEV",
                                             "jsx.createElement"};
    if (jsxRuntimeUsed_ == 0) jsxFirstSpan_ = span;
    jsxRuntimeUsed_ |= 1u << static_cast<unsigned>(which);
    return makeIdent(kNames[static_cast<unsigned>(which)], span);
}

void Parser::insertJsxImports(Module& module) {
    const auto addImport = [&](const std::string& specifier, uint32_t names) {
        if ((jsxRuntimeUsed_ & names) == 0) return;
        static constexpr const char* kExported[] = {"jsx", "jsxs", "Fragment", "jsxDEV",
                                                    "createElement"};
        auto decl = std::make_unique<ImportDecl>();
        decl->span = jsxFirstSpan_;
        decl->specifier = specifier;
        decl->specifierSpan = jsxFirstSpan_;
        for (unsigned i = 0; i < 5; ++i) {
            if ((jsxRuntimeUsed_ & names & (1u << i)) == 0) continue;
            ImportSpecifier spec;
            spec.imported = kExported[i];
            spec.local = std::string("jsx.") + kExported[i];
            spec.span = jsxFirstSpan_;
            decl->specifiers.push_back(std::move(spec));
        }
        module.body.insert(module.body.begin(), std::move(decl));
    };
    const std::string& from = options_.jsx.importSource;
    const uint32_t createElement = 1u << static_cast<unsigned>(JsxRuntimeName::CreateElement);
    addImport(from, createElement);
    addImport(from + (options_.jsx.development ? "/jsx-dev-runtime" : "/jsx-runtime"),
              ~createElement);
}

// `a-b`, `a:b` or `a.b.c`. `spelled` is what the closing tag must repeat.
bool Parser::parseJsxTagName(std::string& spelled, ExprPtr* type) {
    if (!check(TokenKind::JsxName)) {
        error("expected a JSX tag name");
        return false;
    }
    const Token& first = advance();
    spelled = std::string(first.text);
    Span span = first.span;
    if (match(TokenKind::Colon)) {
        span.end = peek().span.end;
        spelled += ":" + std::string(advance().text);
        if (type) *type = makeString(spelled, span);
        return true;
    }
    if (!check(TokenKind::Dot)) {
        if (!type) return true;
        if (spelled == "this") {
            auto self = std::make_unique<ThisExpr>();
            self->span = span;
            *type = std::move(self);
        } else {
            *type = isIntrinsicTag(spelled) ? makeString(spelled, span) : makeIdent(spelled, span);
        }
        return true;
    }
    ExprPtr object;
    if (spelled == "this") {
        object = std::make_unique<ThisExpr>();
        object->span = span;
    } else {
        object = makeIdent(spelled, span);
    }
    while (match(TokenKind::Dot)) {
        const Token& name = advance();
        span.end = name.span.end;
        spelled += "." + std::string(name.text);
        object = makeMember(std::move(object), std::string(name.text), span);
    }
    if (type) *type = std::move(object);
    return true;
}

// `{expr}` with the cursor on the `{`. `out` stays null for a container that
// holds nothing (a comment), which `allowEmpty` admits only among children.
bool Parser::parseJsxContainer(ExprPtr& out, bool allowEmpty) {
    advance();  // '{'
    if (check(TokenKind::RBrace)) {
        if (!allowEmpty) {
            error("a JSX attribute's '{}' must hold an expression");
            return false;
        }
        advance();
        return true;
    }
    if (check(TokenKind::Ellipsis)) {
        const Span dots = advance().span;
        auto spread = std::make_unique<SpreadElement>();
        spread->argument = parseAssign();
        if (!spread->argument) return false;
        spread->span = {dots.begin, spread->argument->span.end, dots.file};
        out = std::move(spread);
    } else {
        out = parseExpr();
        if (!out) return false;
    }
    return expect(TokenKind::RBrace, "'}' to close a JSX expression") != nullptr;
}

// The attributes up to the tag's `>` or `/`. `key` receives the key when the
// automatic runtime takes it apart from the props; `keyAfterSpread` says that
// one was written after a spread, where which of the two wins is only known at
// run time and createElement decides it.
bool Parser::parseJsxAttributes(std::vector<ObjectProp>& props, ExprPtr& key,
                                bool& keyAfterSpread) {
    const bool classic = options_.jsx.classic;
    bool sawSpread = false;
    std::vector<size_t> keyAt;
    while (!check(TokenKind::Greater) && !check(TokenKind::Slash)) {
        if (check(TokenKind::LBrace)) {
            if (peek(1).kind != TokenKind::Ellipsis) {
                error("expected '...' after '{' among JSX attributes");
                return false;
            }
            ExprPtr spread;
            if (!parseJsxContainer(spread, false)) return false;
            props.push_back(makeProp("", std::move(spread)));
            sawSpread = true;
            continue;
        }
        if (!check(TokenKind::JsxName)) {
            error("expected a JSX attribute");
            return false;
        }
        const Token& nameTok = advance();
        std::string name(nameTok.text);
        if (match(TokenKind::Colon)) name += ":" + std::string(advance().text);
        ExprPtr value;
        if (!match(TokenKind::Assign)) {
            value = makeTrue(nameTok.span);
        } else if (check(TokenKind::JsxString)) {
            const Token& str = advance();
            value = makeString(cleanJsxAttribute(str.text.substr(1, str.text.size() - 2)), str.span);
        } else if (check(TokenKind::LBrace)) {
            if (peek(1).kind == TokenKind::Ellipsis) {
                error("a JSX attribute's value may not be a spread");
                return false;
            }
            if (!parseJsxContainer(value, false)) return false;
        } else {
            value = parseJsxElement();
            if (!value) return false;
        }
        if (name == "key" && !classic) {
            if (sawSpread) keyAfterSpread = true;
            keyAt.push_back(props.size());
        }
        props.push_back(makeProp(std::move(name), std::move(value)));
    }
    // createElement reads the key out of the props itself.
    if (keyAfterSpread || keyAt.empty()) return true;
    key = std::move(props[keyAt.back()].value);
    for (size_t i = keyAt.size(); i-- > 0;) {
        props.erase(props.begin() + static_cast<std::ptrdiff_t>(keyAt[i]));
    }
    return true;
}

// The children, and the closing tag, which must name the opening one.
bool Parser::parseJsxChildren(const std::string& openName, Span openSpan,
                              std::vector<ExprPtr>& children) {
    for (;;) {
        if (check(TokenKind::JsxText)) {
            const Token& text = advance();
            std::string cleaned = cleanJsxText(text.text);
            if (!cleaned.empty()) children.push_back(makeString(cleaned, text.span));
            continue;
        }
        if (check(TokenKind::LBrace)) {
            ExprPtr child;
            if (!parseJsxContainer(child, true)) return false;
            if (child) children.push_back(std::move(child));
            continue;
        }
        if (!check(TokenKind::Less)) {
            error("expected JSX children or a closing tag");
            return false;
        }
        if (peek(1).kind != TokenKind::Slash) {
            auto child = parseJsxElement();
            if (!child) return false;
            children.push_back(std::move(child));
            continue;
        }
        const Span closeSpan = advance().span;  // '<'
        advance();                              // '/'
        std::string closeName;
        if (check(TokenKind::JsxName) && !parseJsxTagName(closeName, nullptr)) return false;
        if (closeName != openName) {
            const auto shown = [](const std::string& n) {
                return n.empty() ? std::string("the fragment '<>'") : "'<" + n + ">'";
            };
            diags_.error({closeSpan.begin, peek().span.end, closeSpan.file},
                         "this closing tag is '</" + closeName + ">' but the element open here is " +
                             shown(openName));
            diags_.error(openSpan, "the element was opened here");
            return false;
        }
        return expect(TokenKind::JsxElementEnd, "'>' to end a JSX closing tag") != nullptr;
    }
}

ExprPtr Parser::parseJsxElement() {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return nullptr;
    const Token& open = advance();  // '<'
    Span span = open.span;

    ExprPtr type;
    std::string name;
    std::vector<ObjectProp> props;
    std::vector<ExprPtr> children;
    ExprPtr key;
    bool keyAfterSpread = false;
    if (check(TokenKind::Greater)) {
        span.end = advance().span.end;
    } else {
        if (!parseJsxTagName(name, &type)) return nullptr;
        std::vector<TypeNodePtr> typeArgs;
        if (check(TokenKind::Less) && !parseTypeArguments(typeArgs)) return nullptr;
        span.end = previous().span.end;
        if (!parseJsxAttributes(props, key, keyAfterSpread)) return nullptr;
    }
    const bool isFragment = name.empty();
    if (check(TokenKind::Slash)) {
        advance();
        if (!expect(TokenKind::JsxElementEnd, "'>' to end a JSX tag")) return nullptr;
    } else {
        if (!isFragment) advance();  // '>'
        if (!parseJsxChildren(name, span, children)) return nullptr;
    }
    span.end = previous().span.end;

    const JsxOptions& jsx = options_.jsx;
    std::vector<ExprPtr> args;
    const auto propsObject = [&]() -> ExprPtr {
        auto obj = std::make_unique<ObjectLit>();
        obj->span = span;
        obj->props = std::move(props);
        return obj;
    };

    if (jsx.classic || keyAfterSpread) {
        if (isFragment) {
            type = dottedName(jsx.fragmentFactory, span);
        }
        args.push_back(std::move(type));
        if (props.empty()) {
            auto none = std::make_unique<NullLit>();
            none->span = span;
            args.push_back(std::move(none));
        } else {
            args.push_back(propsObject());
        }
        for (auto& child : children) args.push_back(std::move(child));
        return makeCall(jsx.classic ? dottedName(jsx.factory, span)
                                    : jsxRuntimeRef(JsxRuntimeName::CreateElement, span),
                        std::move(args), span);
    }

    if (isFragment) type = jsxRuntimeRef(JsxRuntimeName::Fragment, span);
    const bool isStatic =
        children.size() > 1 ||
        (children.size() == 1 && ast::exactAs<const SpreadElement*>(children[0].get()));
    if (isStatic) {
        props.push_back(makeProp("children", makeArray(std::move(children), span)));
    } else if (children.size() == 1) {
        props.push_back(makeProp("children", std::move(children[0])));
    }
    args.push_back(std::move(type));
    args.push_back(propsObject());
    if (!jsx.development) {
        if (key) args.push_back(std::move(key));
        return makeCall(
            jsxRuntimeRef(isStatic ? JsxRuntimeName::Jsxs : JsxRuntimeName::Jsx, span),
            std::move(args), span);
    }
    args.push_back(key ? std::move(key) : makeUndefined(span));
    auto isStaticLit = std::make_unique<BoolLit>();
    isStaticLit->span = span;
    isStaticLit->value = isStatic;
    args.push_back(std::move(isStaticLit));
    if (sourceBuffer_) {
        const auto at = sourceBuffer_->lineCol(span.begin);
        auto where = std::make_unique<ObjectLit>();
        where->span = span;
        where->props.push_back(
            makeProp("fileName", makeString(std::string(sourceBuffer_->name()), span)));
        where->props.push_back(makeProp("lineNumber", makeNumber(at.line, span)));
        where->props.push_back(makeProp("columnNumber", makeNumber(at.column, span)));
        args.push_back(std::move(where));
    }
    return makeCall(jsxRuntimeRef(JsxRuntimeName::JsxDev, span), std::move(args), span);
}

}  // namespace bronze
