// ES2026 contextual `using` / `await using` declarations and `for` / `for-in`
// / `for-of` loop parsing (split out of parser_stmt.cpp to keep both files
// cleanly under 1,000 lines).

#include "parse/parser.h"
#include "ast/mutate.h"
#include "ast/queries.h"

namespace bronze {

using namespace ast;

namespace {

bool isUsingTargetToken(const Token& t, bool inForHead) {
    if (t.newlineBefore) return false;
    if (t.kind == TokenKind::Identifier) return true;
    // In `for (using of arr)`, `of` starts the for-of separator rather than a
    // binding named `of`; outside `for (` heads, `using of = ...` is a binding.
    if (!inForHead && t.kind == TokenKind::KwOf) return true;
    // `using {` is no expression either, so it is routed here for the ES2026
    // error. `using[x]` is one: an element of a variable named `using`.
    return t.kind == TokenKind::LBrace;
}

bool patternHasMemberTarget(const BindingPattern& pattern) {
    for (const auto& elem : pattern.elements) {
        if (elem.target) return true;
        if (elem.pattern && patternHasMemberTarget(*elem.pattern)) return true;
    }
    return false;
}

}  // namespace

bool Parser::isUsingDeclStart(bool inForHead) const {
    if (!peek().isWord("using")) return false;
    // `for (using of = r;;)` declares `of`; `for (using of xs)` assigns to
    // `using`.
    if (inForHead && peek(1).kind == TokenKind::KwOf) return peek(2).kind == TokenKind::Assign;
    return isUsingTargetToken(peek(1), inForHead);
}

bool Parser::isAwaitUsingDeclStart(bool inForHead) const {
    if (!peek().isWord("await")) return false;
    const Token& second = peek(1);
    if (second.newlineBefore || !second.isWord("using")) return false;
    if (inForHead && peek(2).kind == TokenKind::KwOf) {
        return peek(3).kind == TokenKind::KwOf || peek(3).kind == TokenKind::Assign;
    }
    return isUsingTargetToken(peek(2), inForHead);
}

bool Parser::parseUsingDecl(std::vector<StmtPtr>& out, bool isAwait, bool isStatement) {
    const Token& kw = advance();  // 'using' or 'await'
    if (isAwait) {
        advance();  // 'using'
        if (!inAsyncBody_ && functionDepth_ > 0) {
            diags_.error(kw.span,
                         "'await using' declaration is only allowed inside async functions or at module top level");
            return false;
        }
    }

    bool first = true;
    for (;;) {
        const uint32_t declBegin = first ? kw.span.begin : peek().span.begin;
        if (check(TokenKind::LBracket) || check(TokenKind::LBrace)) {
            error(isAwait ? "'await using' declaration cannot use a destructuring pattern"
                          : "'using' declaration cannot use a destructuring pattern");
            return false;
        }
        const Token* name = expect(TokenKind::Identifier, "variable name");
        if (!name) return false;
        if (!checkBindingName(name->text, name->span, "variable")) return false;
        if (isAwait && name->text == "await") {
            diags_.error(name->span, "'await' cannot be bound by an 'await using' declaration");
            return false;
        }

        auto decl = std::make_unique<VarDecl>();
        decl->span.begin = declBegin;
        decl->isConst = true;
        decl->isUsing = !isAwait;
        decl->isAwaitUsing = isAwait;
        decl->name = std::string(name->text);

        if (match(TokenKind::Colon)) decl->typeAnnotation = parseTypeAnnotation();
        if (!match(TokenKind::Assign)) {
            error(isAwait ? "'await using' declaration requires an initializer"
                          : "'using' declaration requires an initializer");
            return false;
        }
        decl->init = parseAssign();
        if (!decl->init) return false;
        decl->span.end = peek().span.begin;
        out.push_back(std::move(decl));
        first = false;
        if (!match(TokenKind::Comma)) break;
    }

    return isStatement ? consumeSemicolon("declaration")
                       : expect(TokenKind::Semicolon, "';' after for init") != nullptr;
}

// The binding target of a `for-in` / `for-of` head: optional declaration
// keyword (or none if assigning existing bindings), then a name or a pattern,
// then the type annotation bronze reads and discards (a hint types nothing).
bool Parser::parseForBindingHead(ForBindingHead& head, bool hasDecl) {
    if (hasDecl) {
        if (isAwaitUsingDeclStart(/*inForHead=*/true)) {
            const Token& kw = advance();  // await
            advance();                    // using
            if (!inAsyncBody_ && functionDepth_ > 0) {
                diags_.error(kw.span,
                             "'await using' declaration is only allowed inside async functions or at module top level");
                return false;
            }
            head.isConst = true;
            head.isAwaitUsing = true;
        } else if (isUsingDeclStart(/*inForHead=*/true)) {
            advance();  // using
            head.isConst = true;
            head.isUsing = true;
        } else {
            head.isConst = check(TokenKind::KwConst);
            head.isLet = check(TokenKind::KwLet);
            head.isVar = check(TokenKind::KwVar);
            advance();  // const / let / var
        }
    } else {
        head.isConst = false;
        head.isLet = false;
        head.isVar = false;
    }
    if (check(TokenKind::LBracket) || check(TokenKind::LBrace)) {
        if (head.isUsing || head.isAwaitUsing) {
            error(head.isAwaitUsing ? "'await using' declaration cannot use a destructuring pattern"
                                    : "'using' declaration cannot use a destructuring pattern");
            return false;
        }
        head.pattern = parsePattern();
        if (!head.pattern) return false;
    } else {
        const Token* name = expect(TokenKind::Identifier, "loop variable name");
        if (!name) return false;
        if (!checkBindingName(name->text, name->span, "loop variable")) return false;
        head.name = std::string(name->text);
    }
    if (check(TokenKind::Colon)) {
        advance();
        parseTypeAnnotation();
    }
    return true;
}

// The first clause of a `for (;;)` is parsed [~In] (14.7.4): an `in` operator
// may stand in it only inside brackets or between the `?` and the `:` of a
// conditional. Asked of the tokens, so no expression production has to carry
// the parameter.
bool Parser::checkNoInInForInit() {
    size_t depth = 0;
    size_t conditionals = 0;
    for (size_t i = 0;; ++i) {
        const Token& t = peek(i);
        switch (t.kind) {
            case TokenKind::EndOfFile:
                return true;
            case TokenKind::LParen:
            case TokenKind::LBracket:
            case TokenKind::LBrace:
            case TokenKind::TemplateHead:
                ++depth;
                break;
            case TokenKind::RParen:
            case TokenKind::RBracket:
            case TokenKind::RBrace:
            case TokenKind::TemplateTail:
                if (depth == 0) return true;
                --depth;
                break;
            case TokenKind::Semicolon:
                if (depth == 0) return true;
                break;
            case TokenKind::Question:
                if (depth == 0) ++conditionals;
                break;
            case TokenKind::Colon:
                if (depth == 0 && conditionals > 0) --conditionals;
                break;
            case TokenKind::KwIn:
                if (depth > 0 || conditionals > 0) break;
                if (i > 0 && (peek(i - 1).kind == TokenKind::Dot || peek(i - 1).kind == TokenKind::QuestionDot)) break;
                diags_.error(t.span, "an 'in' in the first clause of a 'for' needs parentheses (ECMA-262 14.7.4)");
                return false;
            default:
                break;
        }
    }
}

StmtPtr Parser::parseFor() {
    const Token& kw = advance();
    // `for await (const x of y)` — async iteration (ECMA-262 14.7.5).
    bool isAwait = false;
    if (peek().isWord("await")) {
        if (!inAsyncBody_ && functionDepth_ > 0) {
            error("'for await' outside an async function");
            return nullptr;
        }
        advance();
        isAwait = true;
    }
    if (!expect(TokenKind::LParen, "'(' after 'for'")) return nullptr;

    const bool hasAwaitUsing = isAwaitUsingDeclStart(/*inForHead=*/true);
    const bool hasUsing = !hasAwaitUsing && isUsingDeclStart(/*inForHead=*/true);
    const bool hasDecl = check(TokenKind::KwConst) ||
                         (check(TokenKind::KwLet) && !letIsName(StatementPosition::List)) ||
                         check(TokenKind::KwVar) || hasUsing || hasAwaitUsing;
    if (!hasDecl && isAssignmentForHead()) return parseForAssignmentHead(kw, isAwait);
    const bool hasTarget = hasDecl || check(TokenKind::Identifier) || check(TokenKind::KwOf) ||
                           check(TokenKind::KwLet) ||
                           check(TokenKind::LBracket) || check(TokenKind::LBrace);
    if (hasTarget) {
        // What comes after the binding TARGET decides which of the three
        // `for` statements this is, and a target can be a pattern of
        // unbounded length — `for (const [k, v] of pairs)` — so the lookahead
        // has to skip a whole group rather than a fixed token count.
        const size_t targetStart = hasAwaitUsing ? 2 : (hasDecl ? 1 : 0);
        const size_t lookahead = skipBindingTarget(targetStart);
        if (peek(lookahead).kind == TokenKind::KwIn) {
            if (isAwait) {
                error("'for await' can only be used with 'of' loops");
                return nullptr;
            }
            if (hasUsing || hasAwaitUsing) {
                error("'using' declarations are not allowed in 'for-in' loops");
                return nullptr;
            }
            ForBindingHead head;
            if (!parseForBindingHead(head, hasDecl)) return nullptr;
            auto stmt = std::make_unique<ForInStmt>();
            stmt->span = kw.span;
            stmt->isConst = head.isConst;
            stmt->isLet = head.isLet;
            stmt->isVar = head.isVar;
            stmt->name = std::move(head.name);
            stmt->pattern = std::move(head.pattern);
            if (!expect(TokenKind::KwIn, "'in' in a for-in header")) return nullptr;
            stmt->object = parseExpr();
            if (!stmt->object) return nullptr;
            if (!expect(TokenKind::RParen, "')' after the enumerated object")) return nullptr;
            stmt->body = parseBlockOrSingleStmt();
            return stmt;
        }
        // `for (async of => {};;)` is an arrow function in an ordinary `for`,
        // and `for (async of xs)` nothing (14.7.5's lookahead restriction).
        const bool asyncHead = !hasDecl && peek().isWord("async");
        if (peek(lookahead).kind == TokenKind::KwOf &&
            !(asyncHead && peek(lookahead + 1).kind == TokenKind::Arrow)) {
            if (asyncHead && !isAwait && lookahead == 1) {
                error("a 'for-of' loop may not assign to a variable named 'async' (ECMA-262 14.7.5)");
                return nullptr;
            }
            ForBindingHead head;
            if (!parseForBindingHead(head, hasDecl)) return nullptr;
            auto stmt = std::make_unique<ForOfStmt>();
            stmt->span = kw.span;
            stmt->isConst = head.isConst;
            stmt->isLet = head.isLet;
            stmt->isVar = head.isVar;
            stmt->isAwait = isAwait;
            stmt->name = std::move(head.name);
            stmt->pattern = std::move(head.pattern);
            if (!expect(TokenKind::KwOf, "'of' in a for-of header")) return nullptr;
            // An AssignmentExpression, where `in` takes a whole Expression.
            stmt->iterable = parseAssign();
            if (!stmt->iterable) return nullptr;
            if (!expect(TokenKind::RParen, "')' after the iterable")) return nullptr;
            std::vector<StmtPtr> parsedBody = parseBlockOrSingleStmt();
            if (head.isUsing || head.isAwaitUsing) {
                // Desugar `for (using x of iter) body` into a per-iteration
                // disposal scope inside the iterator-close handler:
                //   for (const <tmp> of iter) { using x = <tmp>; { body } }
                const size_t ordinal = forHeadOrdinal_++;
                const std::string tmpName =
                    "forhead." + (fileId_ == 0 ? std::to_string(ordinal)
                                               : std::to_string(fileId_) + "." + std::to_string(ordinal));
                auto initId = std::make_unique<Ident>();
                initId->span = kw.span;
                initId->name = tmpName;
                auto usingDecl = std::make_unique<VarDecl>();
                usingDecl->span = kw.span;
                usingDecl->isConst = true;
                usingDecl->isUsing = head.isUsing;
                usingDecl->isAwaitUsing = head.isAwaitUsing;
                if (ast::getReferencedNames(*stmt->iterable).contains(stmt->name)) stmt->deadName = stmt->name;
                usingDecl->name = std::move(stmt->name);
                usingDecl->init = std::move(initId);
                auto innerBlock = std::make_unique<BlockStmt>();
                innerBlock->span = kw.span;
                innerBlock->stmts = std::move(parsedBody);
                stmt->name = tmpName;
                stmt->isConst = true;
                stmt->body.push_back(std::move(usingDecl));
                stmt->body.push_back(std::move(innerBlock));
            } else {
                stmt->body = std::move(parsedBody);
            }
            return stmt;
        }
    }

    if (isAwait) {
        error("'for await' can only be used with 'of' loops");
        return nullptr;
    }

    auto stmt = std::make_unique<ForStmt>();
    stmt->span = kw.span;

    if (!checkNoInInForInit()) return nullptr;
    if (!check(TokenKind::Semicolon)) {
        if (hasAwaitUsing || hasUsing) {
            if (!parseUsingDecl(stmt->init, hasAwaitUsing, /*isStatement=*/false)) return nullptr;
        } else if (hasDecl) {
            // The header takes a whole BindingList: `for (let i = 0, j = n;
            // ...)` declares both in the loop's own scope.
            if (!parseVarDecl(stmt->init, /*isStatement=*/false)) return nullptr;
        } else {
            auto e = parseExpr();
            if (!e) return nullptr;
            expect(TokenKind::Semicolon, "';' after for init");
            auto es = std::make_unique<ExprStmt>();
            es->span = e->span;
            es->expr = std::move(e);
            stmt->init.push_back(std::move(es));
        }
    } else {
        advance();
    }

    if (!check(TokenKind::Semicolon)) {
        stmt->condition = parseExpr();
    }
    expect(TokenKind::Semicolon, "';' after for condition");

    if (!check(TokenKind::RParen)) {
        stmt->update = parseExpr();
    }
    expect(TokenKind::RParen, "')' after for header");

    stmt->body = parseBlockOrSingleStmt();
    return stmt;
}

// A token scan, not a trial parse: a trial parse of `for (a.b; ...)` would
// leave its diagnostics behind. At bracket depth zero a LeftHandSideExpression
// is names, `this`/`super`, `.` links (anything right after a `.` is a
// property name) and bracketed groups — `[...]`, `(...)`, `{...}` — so the
// first depth-zero token outside that set decides: `in` or `of` makes this an
// assignment head, anything else (`;`, `=`, an operator, the closing `)`) an
// ordinary `for`. A lone name is left to the existing name path.
bool Parser::isAssignmentForHead() const {
    size_t depth = 0;
    bool afterDot = false;
    for (size_t i = 0;; ++i) {
        const Token& t = peek(i);
        if (t.kind == TokenKind::EndOfFile) return false;
        if (depth > 0) {
            if (t.kind == TokenKind::LParen || t.kind == TokenKind::LBracket ||
                t.kind == TokenKind::LBrace) {
                ++depth;
            } else if (t.kind == TokenKind::RParen || t.kind == TokenKind::RBracket ||
                       t.kind == TokenKind::RBrace) {
                --depth;
            }
            continue;
        }
        if (afterDot) {
            afterDot = false;
            continue;
        }
        switch (t.kind) {
            case TokenKind::KwOf:
                // `of` at the very start is a name (`for (of of xs)`).
                if (i == 0) continue;
                return i > 1;
            case TokenKind::KwIn:
                return i > 1;
            case TokenKind::LParen:
            case TokenKind::LBracket:
            case TokenKind::LBrace:
                ++depth;
                continue;
            case TokenKind::Dot:
                afterDot = true;
                continue;
            case TokenKind::Identifier:
            case TokenKind::KwLet:
            case TokenKind::KwThis:
            case TokenKind::KwSuper:
                continue;
            default:
                return false;
        }
    }
}

// `for (LHS of xs) body` with a property reference anywhere in LHS becomes
//
//     for (const <t> of xs) { LHS = <t>; { body } }
//
// which is 14.7.5.7 ForIn/OfBodyEvaluation for lhsKind assignment step for
// step: each iteration takes the next value, THEN evaluates the target
// reference (or runs the destructuring assignment) and puts the value, then
// runs the body.
StmtPtr Parser::parseForAssignmentHead(const Token& kw, bool isAwait) {
    ExprPtr lhs = parseUnaryPostfix();
    if (!lhs) return nullptr;
    const bool isIn = check(TokenKind::KwIn);
    if (isIn && isAwait) {
        error("'for await' can only be used with 'of' loops");
        return nullptr;
    }
    advance();  // in / of

    PatternPtr pattern;
    ExprPtr memberTarget;
    std::string assignedName;
    if (auto* ident = ast::nodeAs<Ident*>(lhs.get())) {
        // `for ((x) of xs)`: a parenthesized name is still a name.
        assignedName = ident->name;
    } else if (ast::nodeAs<ArrayLit*>(lhs.get()) || ast::nodeAs<ObjectLit*>(lhs.get())) {
        pattern = patternFromLiteral(std::move(lhs));
        if (!pattern) return nullptr;
    } else if (auto* mem = ast::nodeAs<MemberAccess*>(lhs.get()); mem && !mem->optional) {
        memberTarget = std::move(lhs);
    } else if (ast::nodeAs<SuperMember*>(lhs.get())) {
        memberTarget = std::move(lhs);
    } else if (auto* idx = ast::nodeAs<IndexAccess*>(lhs.get()); idx && !idx->optional) {
        memberTarget = std::move(lhs);
    } else {
        diags_.error(lhs->span,
                     "the left side of a for-in or for-of loop must be a name, a property "
                     "reference or a pattern (ECMA-262 14.7.5.1)");
        return nullptr;
    }

    ExprPtr source = isIn ? parseExpr() : parseAssign();
    if (!source) return nullptr;
    if (!expect(TokenKind::RParen, isIn ? "')' after the enumerated object"
                                        : "')' after the iterable")) {
        return nullptr;
    }
    std::vector<StmtPtr> body = parseBlockOrSingleStmt();
    if (diags_.hasErrors()) return nullptr;

    std::string name;
    if (memberTarget || (pattern && patternHasMemberTarget(*pattern))) {
        const size_t ordinal = forHeadOrdinal_++;
        name = "forhead." +
               (fileId_ == 0 ? std::to_string(ordinal)
                             : std::to_string(fileId_) + "." + std::to_string(ordinal));
        const Span span = memberTarget ? memberTarget->span : pattern->span;
        auto value = std::make_unique<Ident>();
        value->span = span;
        value->name = name;
        ExprPtr assign;
        if (memberTarget) {
            auto bin = std::make_unique<Binary>();
            bin->span = span;
            bin->op = BinaryOp::Assign;
            bin->lhs = std::move(memberTarget);
            bin->rhs = std::move(value);
            assign = std::move(bin);
        } else {
            auto da = std::make_unique<DestructuringAssign>();
            da->span = span;
            da->pattern = std::move(pattern);
            da->value = std::move(value);
            assign = std::move(da);
        }
        auto assignStmt = std::make_unique<ExprStmt>();
        assignStmt->span = span;
        assignStmt->expr = std::move(assign);
        auto block = std::make_unique<BlockStmt>();
        block->span = kw.span;
        block->stmts = std::move(body);
        body.clear();
        body.push_back(std::move(assignStmt));
        body.push_back(std::move(block));
    }

    const bool declares = !name.empty();
    if (!declares && !assignedName.empty()) name = std::move(assignedName);
    if (isIn) {
        auto stmt = std::make_unique<ForInStmt>();
        stmt->span = kw.span;
        stmt->isConst = declares;
        stmt->name = std::move(name);
        stmt->pattern = std::move(pattern);
        stmt->object = std::move(source);
        stmt->body = std::move(body);
        return stmt;
    }
    auto stmt = std::make_unique<ForOfStmt>();
    stmt->span = kw.span;
    stmt->isConst = declares;
    stmt->isAwait = isAwait;
    stmt->name = std::move(name);
    stmt->pattern = std::move(pattern);
    stmt->iterable = std::move(source);
    stmt->body = std::move(body);
    return stmt;
}

}  // namespace bronze
