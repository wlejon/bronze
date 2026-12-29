// Every form that has a parameter list and a body: function declarations and
// expressions, arrows, and classes — which are the same thing again, with the
// bookkeeping that tells each `super` which class it belongs to.

#include "parse/parser.h"
#include "parse/scope_nodes.h"

namespace bronze {

using namespace ast;


StmtPtr Parser::parseFunctionDecl(bool isExported, const std::string& defaultName) {
    FunctionSuperScopeGuard superGuard(*this);
    // The function's type parameters are visible in its parameters, its
    // return annotation and its body, and nowhere else.
    TypeScopeGuard typeScope(*this);
    const Token& kw = advance();  // 'function'
    auto fn = std::make_unique<FunctionDecl>();
    fn->span.begin = kw.span.begin;
    fn->isExported = isExported;
    const bool isGenerator = match(TokenKind::Star);

    if (!defaultName.empty() && !(check(TokenKind::Identifier) || check(TokenKind::KwOf))) {
        // `export default function () {}` (ECMA-262 16.2.3.7): a hoisted
        // declaration with no name. It is still hoisted and still a
        // declaration, so it gets the reserved word `default` as its name —
        // which nothing in the source can spell, so it cannot collide.
        fn->name = defaultName;
    } else {
        const Token* name = expect(TokenKind::Identifier, "function name");
        if (!name) return nullptr;
        if (!checkBindingName(name->text, name->span, "function name")) return nullptr;
        fn->name = std::string(name->text);
    }

    if (check(TokenKind::Less) && !parseTypeParams()) return nullptr;

    // `function* g() {}` takes the same route a generator METHOD does: a
    // FunctionExpr is filled in and its pieces moved across, because a
    // declaration and an expression differ in where the value lands and in
    // nothing about the body.
    if (isGenerator) {
        ast::FunctionExpr shell;
        shell.span = fn->span;
        shell.name = fn->name;
        if (!parseGeneratorTail(shell)) return nullptr;
        if (!checkFunctionName(fn->name, fn->span, shell.strict)) return nullptr;
        fn->params = std::move(shell.params);
        fn->returnType = std::move(shell.returnType);
        fn->body = std::move(shell.body);
        fn->strict = shell.strict;
        fn->isGenerator = true;
        fn->span.end = previous().span.end;
        return fn;
    }

    FunctionScope scope(*this, FunctionForm::Function, /*generator=*/false, /*async=*/false);
    if (!expect(TokenKind::LParen, "'(' after function name")) return nullptr;
    if (!parseParams(fn->params)) return nullptr;
    if (!expect(TokenKind::RParen, "')' after parameters")) return nullptr;
    if (match(TokenKind::Colon)) fn->returnType = parseTypeAnnotation();

    // A body-less signature is a TypeScript overload. In a `.js` file the
    // missing body is the syntax error parseFunctionBody reports.
    if (typescript_ && !check(TokenKind::LBrace)) {
        if (consumeSemicolon("function overload signature")) {
            lastFunctionWasOverload_ = true;
        }
        return nullptr;
    }

    scope.enterBody();
    fn->body = parseFunctionBody(fn->strict);
    if (!checkStrictParams(fn->params, fn->strict)) return nullptr;
    if (!checkFunctionName(fn->name, fn->span, fn->strict)) return nullptr;
    if (diags_.hasErrors()) return nullptr;
    fn->span.end = previous().span.end;
    return fn;
}
// `x => ...`, `(a, b) => ...`, and `<T>(a: T): R => ...`.
bool Parser::looksLikeArrow() const {
    return looksLikeArrowFrom(0);
}

ExprPtr Parser::parseArrowFunction() {
    auto fn = std::make_unique<FunctionExpr>();
    fn->isArrow = true;
    fn->kind = ast::FunctionKind::Arrow;
    fn->span.begin = peek().span.begin;

    TypeScopeGuard typeScope(*this);  // the arrow's type parameters
    if (check(TokenKind::Less) && !parseTypeParams()) return nullptr;

    // Its parameters are read as an expression would be until the `=>` says
    // what they are, so the operators of the code around are errors in them.
    FunctionScope scope(*this, FunctionForm::Arrow, /*generator=*/false, /*async=*/false);
    if (check(TokenKind::Identifier) || check(TokenKind::KwOf)) {
        Param p;
        p.span = peek().span;
        if (!checkBindingName(peek().text, p.span, "parameter")) return nullptr;
        p.name = std::string(advance().text);
        fn->params.push_back(std::move(p));
    } else {
        if (!expect(TokenKind::LParen, "'(' before arrow parameters")) return nullptr;
        if (!parseParams(fn->params)) return nullptr;
        if (!expect(TokenKind::RParen, "')' after arrow parameters")) return nullptr;
        if (match(TokenKind::Colon)) fn->returnType = parseTypeAnnotation(/*inArrowReturn=*/true);
    }
    if (!expect(TokenKind::Arrow, "'=>' after arrow parameters")) return nullptr;

    // An arrow written inside a generator body is not itself a generator, so
    // `yield` is an ordinary identifier in it and `return` an ordinary return.
    scope.enterBody();
    if (check(TokenKind::LBrace)) {
        fn->body = parseFunctionBody(fn->strict);
    } else {
        bodySaysStrict_ = false;
        // A concise body has no Directive Prologue to read — there is no
        // StatementList for one to be the head of — so an arrow written this
        // way is strict exactly when the code around it is.
        fn->strict = strict_;
        // An expression body IS a return, and is stored as one so that
        // every consumer below — capture analysis, inference, lowering —
        // sees one shape of function body and not two.
        auto value = parseAssign();
        if (!value) return nullptr;
        auto ret = std::make_unique<ReturnStmt>();
        ret->span = value->span;
        ret->value = std::move(value);
        fn->body.push_back(std::move(ret));
    }
    if (!checkStrictParams(fn->params, fn->strict)) return nullptr;
    if (diags_.hasErrors()) return nullptr;
    fn->span.end = previous().span.end;
    return fn;
}
// One parameter list, for every function form there is — declaration,
// expression, arrow and class method. One copy, because four copies of this
// loop are four places for the rules below to drift apart.
//
// A parameter is a binding target (a name or a pattern), optionally with a
// default; or a rest parameter, which takes what is left and so must be last
// and can have neither a default nor a pattern.
bool Parser::parseParams(std::vector<ast::Param>& out) {
    bool isFirst = true;
    while (!check(TokenKind::RParen)) {
        if (check(TokenKind::EndOfFile)) {
            error("unterminated parameter list");
            return false;
        }
        // TypeScript `this: SomeType` first parameter is erased at runtime.
        // The `this` parameter, the modifiers and the `?` below are
        // TypeScript's alone. None of them collides with a JavaScript
        // parameter list, but a `.js` file that writes one has written a
        // syntax error, and it gets the error rather than TypeScript's reading.
        if (typescript_ && isFirst && check(TokenKind::KwThis) &&
            peek(1).kind == TokenKind::Colon) {
            isFirst = false;
            advance();  // 'this'
            advance();  // ':'
            if (!parseTypeAnnotation()) return false;
            if (!match(TokenKind::Comma)) break;
            continue;
        }
        isFirst = false;

        // Parameter decorators, TypeScript's own: the class the method belongs
        // to picks them up (parser_class.cpp).
        if (check(TokenKind::At)) {
            if (!options_.legacyDecorators) {
                error("a parameter decorator needs TypeScript's \"experimentalDecorators\"");
                return false;
            }
            std::vector<ExprPtr> decorators;
            if (!parseDecorators(decorators)) return false;
            for (auto& d : decorators) paramDecorators_.emplace_back(out.size(), std::move(d));
        }

        Param p;
        p.span.begin = peek().span.begin;

        // Constructor parameter property modifiers: `public`, `private`,
        // `protected`, `readonly`, `override`. A modifier is one only when the
        // binding follows it on the same line, TypeScript's rule for every
        // modifier word.
        while (typescript_ && check(TokenKind::Identifier) && !peek(1).newlineBefore &&
               (peek().text == "public" || peek().text == "private" ||
                peek().text == "protected" || peek().text == "readonly" ||
                peek().text == "override") &&
               peek(1).kind != TokenKind::Colon && peek(1).kind != TokenKind::Question &&
               peek(1).kind != TokenKind::Assign && peek(1).kind != TokenKind::Comma &&
               peek(1).kind != TokenKind::RParen) {
            advance();
            p.isParameterProperty = true;
        }

        const bool isRest = match(TokenKind::Ellipsis);
        p.isRest = isRest;

        if (check(TokenKind::LBracket) || check(TokenKind::LBrace)) {
            p.pattern = parsePattern();
            if (!p.pattern) return false;
        } else {
            const Token* param = expect(TokenKind::Identifier, "parameter name");
            if (!param) return false;
            // What fires here is the ENCLOSING code's mode. A list belonging to
            // a function whose own directive has not been read yet is checked
            // again by `checkStrictParams`, once the body has said so.
            if (!checkBindingName(param->text, param->span, "parameter")) return false;
            p.name = std::string(param->text);
        }

        if (typescript_ && match(TokenKind::Question)) {
            p.isOptional = true;
        }
        if (match(TokenKind::Colon)) {
            auto annotation = parseTypeAnnotation();
            if (!annotation) return false;
            // An optional parameter holds `undefined` when the argument is
            // left out, whatever its annotation says, so what it claims is
            // the union of the two.
            if (p.isOptional) {
                auto widened = std::make_shared<ast::TypeNode>();
                widened->kind = ast::TypeNodeKind::Union;
                widened->span = annotation->span;
                auto undefinedType = std::make_shared<ast::TypeNode>();
                undefinedType->kind = ast::TypeNodeKind::Keyword;
                undefinedType->name = "undefined";
                undefinedType->span = annotation->span;
                widened->types = {std::move(annotation), std::move(undefinedType)};
                annotation = std::move(widened);
            }
            p.typeAnnotation = std::move(annotation);
        }
        if (check(TokenKind::Assign)) {
            if (isRest) {
                error("a rest parameter may not have a default value");
                return false;
            }
            advance();
            p.defaultValue = parseAssign();
            if (!p.defaultValue) return false;
        }
        p.span.end = peek().span.begin;
        out.push_back(std::move(p));

        if (isRest) {
            if (!check(TokenKind::RParen)) {
                error("a rest parameter must be the last parameter");
                return false;
            }
            break;
        }
        if (!match(TokenKind::Comma)) break;
    }
    return true;
}

// `get k() {}` / `set k(v) {}`, with the contextual `get` or `set` already
// consumed. Object literals and class bodies share this because they share
// the whole of the syntax: what differs is the enumerable attribute the
// runtime gives the result, which is the caller's to decide.
//
// The arity rules are 15.4.1's and are early errors, not runtime ones: a
// getter that took a parameter could never be given one, and a setter that
// took none would silently discard every write.
std::unique_ptr<ast::FunctionExpr> Parser::parseAccessorMember(ast::AccessorKind kind,
                                                               std::string& outName,
                                                               ast::ExprPtr* outKeyExpr,
                                                               const std::function<ast::ExprPtr()>& parseKey) {
    const bool isGetter = kind == ast::AccessorKind::Getter;
    const char* word = isGetter ? "getter" : "setter";

    // The `get` or `set` itself: both call sites consume it immediately before
    // entering, so it is the token behind the cursor here. 15.4.1 makes the
    // keyword part of the MethodDefinition, so it is part of the text
    // `Function.prototype.toString` returns — and it has to be read NOW,
    // before the name below moves the cursor past it.
    const Span defSpan = previous().span;
    if (check(TokenKind::LBracket)) {
        if (!outKeyExpr) {
            error((std::string("unsupported construct: a computed ") + word +
                   " name (`get [e]() {}`)")
                      .c_str());
            return nullptr;
        }
        advance();  // '['
        *outKeyExpr = parseKey ? parseKey() : parseAssign();
        if (!*outKeyExpr || !expect(TokenKind::RBracket, "']' after computed accessor name")) {
            return nullptr;
        }
        outName = isGetter ? "get computed" : "set computed";
    } else if (check(TokenKind::StringLiteral)) {
        const Token& sTok = advance();
        outName = decodeStringLiteral(sTok.text.substr(1, sTok.text.size() - 2), sTok.span);
    } else if (check(TokenKind::NumberLiteral)) {
        // `get 4() {}`, `set 0x10(v) {}`, `get 1n() {}`: the name is
        // ToString of the literal's value (13.2.5.5, 7.1.19), which is the
        // runtime's number and bignum formatting, so the literal becomes the
        // key expression and the accessor is defined as a computed one is —
        // the same route a numeric data key or method already takes.
        if (!outKeyExpr) {
            error((std::string("unsupported construct: a numeric ") + word + " name here").c_str());
            return nullptr;
        }
        *outKeyExpr = parsePrimary();
        if (!*outKeyExpr) return nullptr;
        outName = isGetter ? "get computed" : "set computed";
    } else if (isIdentifierName(peek().kind) || check(TokenKind::PrivateName)) {
        // A PrivateName reaches here only from a class body: an object
        // literal's `get`/`set` lookahead does not admit one, so `{ get #x() {}
        // }` never becomes an accessor and is refused where it is written.
        outName = std::string(advance().text);
    } else {
        error((std::string("expected a ") + word +
               " name: an identifier, a string or numeric literal, or a computed name")
                  .c_str());
        return nullptr;
    }

    auto fn = std::make_unique<FunctionExpr>();
    fn->span.begin = defSpan.begin;
    fn->kind = ast::FunctionKind::Accessor;
    fn->name = (outKeyExpr && *outKeyExpr)
                   ? outName
                   : (std::string(isGetter ? "get " : "set ") + outName);
    FunctionScope scope(*this, FunctionForm::Function, /*generator=*/false, /*async=*/false);
    if (!expect(TokenKind::LParen, "'(' after an accessor name")) return nullptr;
    if (!parseParams(fn->params)) return nullptr;
    if (!expect(TokenKind::RParen, "')' after accessor parameters")) return nullptr;
    if (match(TokenKind::Colon)) fn->returnType = parseTypeAnnotation();

    const size_t want = isGetter ? 0u : 1u;
    if (fn->params.size() != want) {
        error((std::string("a ") + word + " must take exactly " +
               (isGetter ? "no parameters" : "one parameter"))
                  .c_str());
        return nullptr;
    }
    if (!fn->params.empty() && fn->params[0].isRest) {
        error("a setter's parameter may not be a rest parameter");
        return nullptr;
    }

    scope.enterBody();
    fn->body = parseFunctionBody(fn->strict);
    if (!checkStrictParams(fn->params, fn->strict)) return nullptr;
    if (diags_.hasErrors()) return nullptr;
    fn->span.end = previous().span.end;
    return fn;
}

// `m(params) { body }` with the name already consumed — the tail of every
// MethodDefinition (ECMA-262 15.4), which an object literal and a class body
// spell identically.
//
// A method's `super` is resolved against its HOME OBJECT, and an object
// literal's home object is the literal. bronze resolves `super` by the class
// name the parser is inside, so an object literal method nested in a class
// method must not inherit that binding: `super.m()` there would silently call
// the enclosing class's parent. The two fields are therefore saved and cleared
// for the body, which turns that into the existing "super outside a class
// method" error.
std::unique_ptr<ast::FunctionExpr> Parser::parseMethodTail(const std::string& name,
                                                           Span nameSpan,
                                                           const std::string& homeName,
                                                           bool* usedSuper) {
    auto fn = std::make_unique<FunctionExpr>();
    fn->span.begin = nameSpan.begin;
    fn->name = name;
    fn->kind = ast::FunctionKind::Method;
    TypeScopeGuard typeScope(*this);  // the method's type parameters
    if (check(TokenKind::Less) && !parseTypeParams()) return nullptr;
    ObjectMethodSuperScopeGuard superGuard(*this, homeName, usedSuper);
    FunctionScope scope(*this, FunctionForm::Function, /*generator=*/false, /*async=*/false);
    if (!expect(TokenKind::LParen, "'(' after a method name")) return nullptr;
    if (!parseParams(fn->params)) return nullptr;
    if (!expect(TokenKind::RParen, "')' after method parameters")) return nullptr;
    if (match(TokenKind::Colon)) fn->returnType = parseTypeAnnotation();

    scope.enterBody();
    fn->body = parseFunctionBody(fn->strict);

    if (!checkStrictParams(fn->params, fn->strict)) return nullptr;
    if (diags_.hasErrors()) return nullptr;
    fn->span.end = previous().span.end;
    return fn;
}

// `super(...)`, `super.m` and `super[e]` — legal inside a class method (with extends)
// or inside an object-literal method.
ExprPtr Parser::parseSuper() {
    const Token& kw = advance();  // 'super'
    if (superBindingKind_ == SuperBindingKind::None && (nameRules_.callersSuper || nameRules_.callersSuperCall)) {
        return parseCallersSuper(kw);
    }
    if (superBindingKind_ == SuperBindingKind::None) {
        error("unsupported construct: super outside a class method");
        return nullptr;
    }
    if (superBindingKind_ == SuperBindingKind::ObjectLiteral) {
        if (check(TokenKind::LParen)) {
            error("unsupported construct: super() in an object literal method");
            return nullptr;
        }
        if (currentHomeObjectUsedSuper_) {
            *currentHomeObjectUsedSuper_ = true;
        }
        if (match(TokenKind::Dot)) {
            const Token* member = expectPropertyName("property name after 'super.'");
            if (!member) return nullptr;
            auto mem = std::make_unique<SuperMember>();
            mem->span = {kw.span.begin, member->span.end};
            mem->homeBinding = currentHomeObjectName_;
            mem->property = std::string(member->text);
            mem->fromObjectLiteral = true;
            return mem;
        }
        if (match(TokenKind::LBracket)) {
            auto keyExpr = parseExpr();
            if (!keyExpr || !expect(TokenKind::RBracket, "']' after computed super member")) {
                return nullptr;
            }
            auto mem = std::make_unique<SuperMember>();
            mem->span = {kw.span.begin, previous().span.end};
            mem->homeBinding = currentHomeObjectName_;
            mem->propertyExpr = std::move(keyExpr);
            mem->fromObjectLiteral = true;
            return mem;
        }
        error("super must have a property read from it");
        return nullptr;
    }

    // superBindingKind_ == SuperBindingKind::Class
    // `super.x` needs no `extends`: the lookup starts at %Object.prototype%, or
    // at %Function.prototype% for a static element. `super()` does.
    currentClassHomeUsed_ = true;
    if (check(TokenKind::LParen)) {
        if (!nameRules_.superCallAllowed || (currentClassSuper_.empty() && !currentClassSuperExpr_)) {
            error("super() may only be called in the constructor of a class that extends another");
            return nullptr;
        }
        advance();
        auto call = std::make_unique<SuperCall>();
        call->span.begin = kw.span.begin;
        call->homeBinding = ast::kClassCtorBinding + currentClassHome_;
        if (!parseArgumentList(call->args)) return nullptr;
        call->span.end = peek().span.begin;
        return call;
    }
    if (match(TokenKind::Dot)) {
        const Token* member = expectPropertyName("property name after 'super.'");
        if (!member) return nullptr;
        auto mem = std::make_unique<SuperMember>();
        mem->span = {kw.span.begin, member->span.end};
        mem->homeBinding = (inStaticElement_ ? ast::kClassCtorBinding : ast::kClassProtoBinding) + currentClassHome_;
        mem->property = std::string(member->text);
        mem->fromStatic = inStaticElement_;
        return mem;
    }
    if (match(TokenKind::LBracket)) {
        auto keyExpr = parseExpr();
        if (!keyExpr || !expect(TokenKind::RBracket, "']' after computed super member")) {
            return nullptr;
        }
        auto mem = std::make_unique<SuperMember>();
        mem->span = {kw.span.begin, previous().span.end};
        mem->homeBinding = (inStaticElement_ ? ast::kClassCtorBinding : ast::kClassProtoBinding) + currentClassHome_;
        mem->propertyExpr = std::move(keyExpr);
        mem->fromStatic = inStaticElement_;
        return mem;
    }
    error("super must be called or have a property read from it");
    return nullptr;
}

// `super` in eval code, outside its own functions: its caller's.
ExprPtr Parser::parseCallersSuper(const Token& kw) {
    if (check(TokenKind::LParen) && nameRules_.callersSuperCall) {
        advance();
        std::vector<ExprPtr> args;
        if (!parseArgumentList(args)) return nullptr;
        return with_scope::callersSuperCall(std::move(args), {kw.span.begin, previous().span.end});
    }
    if (nameRules_.callersSuper && match(TokenKind::Dot)) {
        const Token* member = expectPropertyName("property name after 'super.'");
        if (!member) return nullptr;
        const Span span{kw.span.begin, member->span.end};
        return with_scope::callersSuper(with_scope::text(std::string(member->text), span), span);
    }
    if (nameRules_.callersSuper && match(TokenKind::LBracket)) {
        auto key = parseExpr();
        if (!key || !expect(TokenKind::RBracket, "']' after computed super member")) return nullptr;
        return with_scope::callersSuper(std::move(key), {kw.span.begin, previous().span.end});
    }
    error("'super' may not be written here in eval code");
    return nullptr;
}

std::shared_ptr<const ast::EvalSite> Parser::evalSite() {
    auto site = std::make_shared<ast::EvalSite>();
    if (superBindingKind_ == SuperBindingKind::ObjectLiteral) {
        if (currentHomeObjectUsedSuper_) *currentHomeObjectUsedSuper_ = true;
        site->superMember = true;
        site->superHome = currentHomeObjectName_;
        site->superFromObjectLiteral = true;
    } else if (superBindingKind_ == SuperBindingKind::Class) {
        currentClassHomeUsed_ = true;
        site->superMember = true;
        site->superHome = (inStaticElement_ ? ast::kClassCtorBinding : ast::kClassProtoBinding) + currentClassHome_;
        site->superFromStatic = inStaticElement_;
        site->superCall = nameRules_.superCallAllowed && (!currentClassSuper_.empty() || currentClassSuperExpr_);
        if (site->superCall) site->superCallHome = ast::kClassCtorBinding + currentClassHome_;
    } else {
        site->superMember = site->callersSuper = nameRules_.callersSuper;
        site->superCall = nameRules_.callersSuperCall;
    }
    site->argumentsBarred = nameRules_.argumentsBarred && !nameRules_.inStaticBlock;
    site->hasNewTarget = nameRules_.hasNewTarget;
    site->newTargetUndefined = nameRules_.argumentsBarred;
    const auto add = [&](const std::string& name, size_t callers) {
        for (const auto& [seen, number] : site->privateNames) {
            if (seen == name) return;
        }
        site->privateNames.emplace_back(name, callers);
    };
    for (size_t i = privateScopes_.size(); i-- > 0;) {
        for (const std::string& name : privateScopes_[i].declared) add(name, 0);
    }
    for (const std::string& name : evalCaller_.privateNames) add(name, evalCaller_.numberOf(name));
    return site;
}

ExprPtr Parser::parseFunctionExpr() {
    const Token& kw = advance();  // 'function'
    auto fn = std::make_unique<FunctionExpr>();
    fn->span.begin = kw.span.begin;
    fn->kind = ast::FunctionKind::Normal;
    const bool isGenerator = match(TokenKind::Star);

    // An expression's own name is bound inside it, so what is reserved there
    // is reserved of the name (15.5: `function* yield() {}` is an error).
    FunctionSuperScopeGuard superGuard(*this);
    FunctionScope scope(*this, FunctionForm::Function, isGenerator, /*async=*/false);
    Span nameSpan;
    if (check(TokenKind::Identifier) || check(TokenKind::KwOf)) {
        const Token& nameTok = advance();
        nameSpan = nameTok.span;
        if (!checkBindingName(nameTok.text, nameTok.span, "function name")) return nullptr;
        fn->name = std::string(nameTok.text);
    }

    TypeScopeGuard typeScope(*this);  // the function's type parameters
    if (check(TokenKind::Less) && !parseTypeParams()) return nullptr;

    if (isGenerator) {
        if (!parseGeneratorTail(*fn)) return nullptr;
        if (!checkFunctionName(fn->name, nameSpan, fn->strict)) return nullptr;
        return fn;
    }

    if (!expect(TokenKind::LParen, "'(' after function")) return nullptr;
    if (!parseParams(fn->params)) return nullptr;
    if (!expect(TokenKind::RParen, "')' after parameters")) return nullptr;
    if (match(TokenKind::Colon)) fn->returnType = parseTypeAnnotation();

    scope.enterBody();
    fn->body = parseFunctionBody(fn->strict);
    if (!checkStrictParams(fn->params, fn->strict)) return nullptr;
    if (!checkFunctionName(fn->name, nameSpan, fn->strict)) return nullptr;
    if (diags_.hasErrors()) return nullptr;
    fn->span.end = previous().span.end;
    return fn;
}

}  // namespace bronze
