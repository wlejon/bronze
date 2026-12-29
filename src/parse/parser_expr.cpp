// Expressions: precedence-climbing over the binary operators, the unary and
// suffix forms, and the primary operands that are not literals.

#include "parse/parser.h"
#include "parse/scope_nodes.h"
#include "ast/ast.h"
#include "ast/mutate.h"
#include "parse/with_scope.h"

namespace bronze {

using namespace ast;

namespace {

// The binding ladder of ECMA-262 13, loosest rung first. Assignment is NOT
// on it: it is right-associative and its left side is a target rather than
// an operand, so it has its own production (`parseAssign`). Neither is the
// comma operator, which is looser than assignment and lives in `parseExpr`.
enum Precedence : int {
    kPrecNullish = 1,   // ??
    kPrecLogicalOr,     // ||
    kPrecLogicalAnd,    // &&
    kPrecBitOr,         // |
    kPrecBitXor,        // ^
    kPrecBitAnd,        // &
    kPrecEquality,      // == != === !==
    kPrecRelational,    // < > <= >= in instanceof
    kPrecShift,         // << >> >>>
    kPrecAdditive,      // + -
    kPrecMultiplicative,// * / %
    kPrecExponent,      // **
};

struct OpInfo {
    BinaryOp op;
    int precedence;
};
const OpInfo* binaryOpInfo(TokenKind kind) {
    static constexpr struct {
        TokenKind kind;
        OpInfo info;
    } kOps[] = {
        {TokenKind::QuestionQuestion, {BinaryOp::NullishCoalescing, kPrecNullish}},
        {TokenKind::PipePipe, {BinaryOp::LogicalOr, kPrecLogicalOr}},
        {TokenKind::AmpAmp, {BinaryOp::LogicalAnd, kPrecLogicalAnd}},
        {TokenKind::Pipe, {BinaryOp::BitOr, kPrecBitOr}},
        {TokenKind::Caret, {BinaryOp::BitXor, kPrecBitXor}},
        {TokenKind::Amp, {BinaryOp::BitAnd, kPrecBitAnd}},
        {TokenKind::EqualEqualEqual, {BinaryOp::StrictEq, kPrecEquality}},
        {TokenKind::BangEqualEqual, {BinaryOp::StrictNe, kPrecEquality}},
        {TokenKind::EqualEqual, {BinaryOp::Eq, kPrecEquality}},
        {TokenKind::BangEqual, {BinaryOp::Ne, kPrecEquality}},
        {TokenKind::Less, {BinaryOp::Less, kPrecRelational}},
        {TokenKind::Greater, {BinaryOp::Greater, kPrecRelational}},
        {TokenKind::LessEqual, {BinaryOp::LessEqual, kPrecRelational}},
        {TokenKind::GreaterEqual, {BinaryOp::GreaterEqual, kPrecRelational}},
        {TokenKind::KwIn, {BinaryOp::In, kPrecRelational}},
        {TokenKind::KwInstanceof, {BinaryOp::InstanceOf, kPrecRelational}},
        {TokenKind::LessLess, {BinaryOp::Shl, kPrecShift}},
        {TokenKind::GreaterGreater, {BinaryOp::Shr, kPrecShift}},
        {TokenKind::GreaterGreaterGreater, {BinaryOp::UShr, kPrecShift}},
        {TokenKind::Plus, {BinaryOp::Add, kPrecAdditive}},
        {TokenKind::Minus, {BinaryOp::Sub, kPrecAdditive}},
        {TokenKind::Star, {BinaryOp::Mul, kPrecMultiplicative}},
        {TokenKind::Slash, {BinaryOp::Div, kPrecMultiplicative}},
        {TokenKind::Percent, {BinaryOp::Mod, kPrecMultiplicative}},
        {TokenKind::StarStar, {BinaryOp::Exp, kPrecExponent}},
    };
    for (const auto& entry : kOps)
        if (entry.kind == kind) return &entry.info;
    return nullptr;
}

// The assignment operators, which are their own production: right
// associative, and with a TARGET rather than an operand on the left.
bool assignmentOp(TokenKind kind, BinaryOp& out) {
    switch (kind) {
        case TokenKind::Assign: out = BinaryOp::Assign; return true;
        case TokenKind::PlusAssign: out = BinaryOp::PlusAssign; return true;
        case TokenKind::MinusAssign: out = BinaryOp::MinusAssign; return true;
        case TokenKind::StarAssign: out = BinaryOp::StarAssign; return true;
        case TokenKind::SlashAssign: out = BinaryOp::SlashAssign; return true;
        case TokenKind::PercentAssign: out = BinaryOp::PercentAssign; return true;
        case TokenKind::AmpAssign: out = BinaryOp::AmpAssign; return true;
        case TokenKind::PipeAssign: out = BinaryOp::PipeAssign; return true;
        case TokenKind::CaretAssign: out = BinaryOp::CaretAssign; return true;
        case TokenKind::LessLessAssign: out = BinaryOp::ShlAssign; return true;
        case TokenKind::GreaterGreaterAssign: out = BinaryOp::ShrAssign; return true;
        case TokenKind::GreaterGreaterGreaterAssign: out = BinaryOp::UShrAssign; return true;
        case TokenKind::StarStarAssign: out = BinaryOp::ExpAssign; return true;
        case TokenKind::PipePipeAssign: out = BinaryOp::LogicalOrAssign; return true;
        case TokenKind::AmpAmpAssign: out = BinaryOp::LogicalAndAssign; return true;
        case TokenKind::QuestionQuestionAssign: out = BinaryOp::NullishAssign; return true;
        default: return false;
    }
}

// `??` and the two logical operators may not be mixed without parentheses:
// ECMA-262 states CoalesceExpression over BitwiseORExpression operands, so
// neither `a ?? b || c` nor `a || b ?? c` is a program. The check is over
// the *unparenthesized* form, which is the only reason `Expr` records that.
bool mixesWith(const Expr* e, BinaryOp a, BinaryOp b) {
    if (e == nullptr || e->parenthesized) return false;
    const auto* bin = ast::exactAs<const Binary*>(e);
    return bin != nullptr && (bin->op == a || bin->op == b);
}

}  // namespace

// *Expression*: one or more AssignmentExpressions separated by the comma
// operator, which evaluates its left operand for effect and yields its
// right. Left-associative, and looser than everything else there is.
ExprPtr Parser::parseExpr() {
    auto expr = parseAssign();
    if (!expr) return nullptr;
    while (check(TokenKind::Comma)) {
        advance();
        const uint32_t height = exprHeight_;
        auto rhs = parseAssign();
        if (!rhs || !growChain(height)) return nullptr;
        noteInnerHeight();
        auto bin = std::make_unique<Binary>();
        bin->span = {expr->span.begin, rhs->span.end};
        bin->op = BinaryOp::Comma;
        bin->lhs = std::move(expr);
        bin->rhs = std::move(rhs);
        expr = std::move(bin);
    }
    return expr;
}

// *AssignmentExpression*. The target is parsed as an ordinary conditional
// expression and validated in lowering, which is where the member and index
// forms are already distinguished; the right side recurses through here, so
// `a = b = c` is `a = (b = c)` and `x = cond ? p : q` assigns the CONDITIONAL
// rather than testing the assignment.
ExprPtr Parser::parseAssign() {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return nullptr;
    struct NoteHeight {
        Parser& p;
        ~NoteHeight() { p.noteInnerHeight(); }
    } const noteHeight{*this};
    // `yield` is not a reserved word: it is an ordinary identifier everywhere
    // except inside a generator body, where it is an operator whose production
    // is an AssignmentExpression (ECMA-262 15.5.1) — which is exactly this
    // level. Anywhere lower and `yield a + 1` would yield `a` and then add.
    if (inGeneratorBody_ && peek().isWord("yield")) {
        return parseYieldExpr();
    }
    // `async x =>` / `async (…) =>` — decided before the plain arrow test,
    // because the plain test would read the `async` as a one-parameter arrow
    // head (`async => …` is a legal arrow whose parameter is named `async`,
    // and that reading survives exactly because this check demands an arrow
    // AFTER the async).
    if (asyncModifiesArrow()) return parseAsyncArrow();
    if (looksLikeArrow()) return parseArrowFunction();
    auto lhs = parseConditional();
    if (!lhs) return nullptr;
    BinaryOp op{};
    if (!assignmentOp(peek().kind, op)) return lhs;
    // `a?.b = 1` is an early error (ECMA-262 13.3.9 / 13.15.1): the left side
    // of an assignment is a target, and a chain that may decide not to
    // evaluate is not one. `(a?.b).c = 1` is legal and reaches here with a
    // parenthesized base, which `containsOptionalLink` stops at.
    if (ast::containsOptionalLink(*lhs)) {
        error("an optional chain is not a valid assignment target");
        return nullptr;
    }
    if (!checkStrictAssignmentTarget(*lhs)) return nullptr;
    // `undefined = v` writes the binding of that name: a shadowing one, or
    // the global object's read-only property (a no-op in sloppy code, a
    // TypeError in strict). The target is the identifier, not the literal.
    if (ast::nodeAs<UndefinedLit*>(lhs.get())) {
        auto name = std::make_unique<Ident>();
        name->span = lhs->span;
        name->name = "undefined";
        lhs = std::move(name);
    }
    // `[a, b] = pair` and `({ x } = o)`. Nothing before the `=` distinguishes
    // the pattern from the literal that covers it, which is why ECMA-262
    // 13.15.5 refines it exactly here — at the token that reveals which one
    // the source meant. A COMPOUND operator has no such reading: `[a] += x`
    // would have to read the pattern as a value first.
    const bool literalTarget =
        ast::nodeAs<ArrayLit*>(lhs.get()) != nullptr || ast::nodeAs<ObjectLit*>(lhs.get()) != nullptr;
    if (literalTarget) {
        if (lhs->parenthesized) {
            error("a destructuring pattern may not be parenthesized");
            return nullptr;
        }
        if (op != BinaryOp::Assign) {
            error("a destructuring pattern may only be the target of '='");
            return nullptr;
        }
        const uint32_t begin = lhs->span.begin;
        advance();
        auto pattern = patternFromLiteral(std::move(lhs));
        if (!pattern) return nullptr;
        auto rhs = parseAssign();
        if (!rhs) return nullptr;
        auto node = std::make_unique<DestructuringAssign>();
        node->span = {begin, rhs->span.end};
        node->pattern = std::move(pattern);
        node->value = std::move(rhs);
        return node;
    }
    advance();
    auto rhs = parseAssign();
    if (!rhs) return nullptr;
    auto bin = std::make_unique<Binary>();
    bin->span = {lhs->span.begin, rhs->span.end};
    bin->op = op;
    bin->lhs = std::move(lhs);
    bin->rhs = std::move(rhs);
    return bin;
}

// *ConditionalExpression*. Both arms are AssignmentExpressions, so a comma
// inside one belongs to the enclosing list and not to the conditional.
ExprPtr Parser::parseConditional() {
    auto expr = parseBinary(kPrecNullish);
    if (!expr) return nullptr;
    if (!match(TokenKind::Question)) return expr;
    noteInnerHeight();
    auto ternary = std::make_unique<Ternary>();
    ternary->span.begin = expr->span.begin;
    ternary->condition = std::move(expr);
    const bool savedInThen = inConditionalThen_;
    inConditionalThen_ = true;
    ternary->thenExpr = parseAssign();
    inConditionalThen_ = savedInThen;
    if (!ternary->thenExpr) return nullptr;
    if (!expect(TokenKind::Colon, "':' in ternary expression")) return nullptr;
    ternary->elseExpr = parseAssign();
    if (!ternary->elseExpr) return nullptr;
    ternary->span.end = ternary->elseExpr->span.end;
    return ternary;
}

ExprPtr Parser::parseBinary(int minPrecedence) {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return nullptr;
    const bool privateIn = check(TokenKind::PrivateName) && minPrecedence <= kPrecRelational;
    auto lhs = privateIn ? parsePrivateNameOperand() : parseUnaryPrefix();
    if (!lhs) return nullptr;
    bool lhsIsUnary = !privateIn && lastOperandIsUnary_;
    for (;;) {
        // `expr as T` / `expr satisfies T`, TypeScript only. Never across a
        // line break, which is TypeScript's own rule and the one that keeps
        // `x\nas(y)` the two statements ASI makes of it.
        if (typescript_ && minPrecedence <= kPrecRelational && check(TokenKind::Identifier) &&
            !atLineBreak() && (peek().text == "as" || peek().text == "satisfies")) {
            const std::string_view kw = advance().text;
            if (kw == "as" && match(TokenKind::KwConst)) {
                // `expr as const`
            } else {
                if (!parseTypeAnnotation()) return nullptr;
            }
            lhs->span.end = previous().span.end;
            lhsIsUnary = false;
            continue;
        }
        const OpInfo* info = binaryOpInfo(peek().kind);
        if (!info || info->precedence < minPrecedence) return lhs;
        if (info->op == BinaryOp::Exp && lhsIsUnary) {
            // Diagnosed rather than resolved: ECMA-262 refuses to pick a
            // reading for `-2 ** 2`, because both `(-2) ** 2` and `-(2 ** 2)`
            // are things a programmer plausibly meant and they differ.
            error("'**' cannot have an unparenthesized unary operand on its left "
                  "(write (-x) ** y or -(x ** y))");
            return nullptr;
        }
        if (info->op == BinaryOp::NullishCoalescing &&
            mixesWith(lhs.get(), BinaryOp::LogicalAnd, BinaryOp::LogicalOr)) {
            error("'?" "?' cannot be mixed with '&&' or '||' without parentheses");
            return nullptr;
        }
        if ((info->op == BinaryOp::LogicalAnd || info->op == BinaryOp::LogicalOr) &&
            mixesWith(lhs.get(), BinaryOp::NullishCoalescing,
                      BinaryOp::NullishCoalescing)) {
            error("'?" "?' cannot be mixed with '&&' or '||' without parentheses");
            return nullptr;
        }
        advance();
        // `**` is the one right-associative binary operator, so its right
        // operand is parsed at its OWN precedence rather than one above it:
        // `2 ** 3 ** 2` is `2 ** (3 ** 2)`.
        const int rhsMin =
            info->op == BinaryOp::Exp ? info->precedence : info->precedence + 1;
        const uint32_t height = exprHeight_;
        auto rhs = parseBinary(rhsMin);
        if (!rhs || !growChain(height)) return nullptr;
        if (info->op == BinaryOp::NullishCoalescing &&
            mixesWith(rhs.get(), BinaryOp::LogicalAnd, BinaryOp::LogicalOr)) {
            error("'?" "?' cannot be mixed with '&&' or '||' without parentheses");
            return nullptr;
        }
        // `#x in o` of a name the caller of eval code has.
        const auto* name = ast::exactAs<const Ident*>(lhs.get());
        if (const size_t callers = name && name->name.starts_with('#') && !privateNameInScope(name->name)
                                       ? evalCaller_.numberOf(name->name)
                                       : 0) {
            const Span span{lhs->span.begin, rhs->span.end};
            lhs = with_scope::callersPrivateIn(callers, std::move(rhs), span);
            lhsIsUnary = false;
            continue;
        }
        auto bin = std::make_unique<Binary>();
        bin->span = {lhs->span.begin, rhs->span.end};
        bin->op = info->op;
        bin->lhs = std::move(lhs);
        bin->rhs = std::move(rhs);
        lhs = std::move(bin);
        lhsIsUnary = false;
    }
}

// *UnaryExpression*, plus the update forms below it. Every path sets
// `lastOperandIsUnary_` on its way out — never on the way in, because
// anything parsed BELOW this call (a parenthesized `-2`, an argument list
// holding one) would leave the flag set from an operand that is not this
// one. It is read by `parseBinary` immediately after this returns, to decide
// whether a `**` has a legal left side: an UpdateExpression (`++a`, `a--`,
// a call, a literal, a parenthesized anything) may be one and a
// UnaryExpression may not.
ExprPtr Parser::parseUnaryPrefix() {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return nullptr;
    const Token& t = peek();
    if (t.isWord("await")) {
        // A script's own code may `await`, which is bronze's extension of it.
        // The word is a name there too where nothing it could wait for follows:
        // `await = 1`, `await.x`, `f(await)`.
        const auto namesBinding = [&] {
            if (moduleCode_ || inAsyncBody_) return false;
            switch (peek(1).kind) {
                case TokenKind::Assign: case TokenKind::Semicolon: case TokenKind::EndOfFile:
                case TokenKind::Comma: case TokenKind::Dot: case TokenKind::RParen:
                case TokenKind::RBracket: case TokenKind::RBrace: case TokenKind::Colon:
                case TokenKind::Question:
                    return true;
                default:
                    return false;
            }
        };
        if (inAsyncBody_ || (functionDepth_ == 0 && !namesBinding())) {
            // An AwaitExpression is a *UnaryExpression* (13.3), so it parses
            // at exactly this rung — which is also what refuses it on the
            // left of `**`, the same way every other unary operand is.
            auto await = parseAwaitExpr();
            lastOperandIsUnary_ = true;
            return await;
        }
        // Outside an async body `await` is an ordinary identifier — `let
        // await = 1`, `await(x)` a call — and stays one. What cannot be one
        // is `await <operand>`: two adjacent expression heads are never a
        // program, so the shape is named for what it is instead of dying as
        // "expected ';'" three tokens later.
        const TokenKind next = peek(1).kind;
        const bool operandFollows =
            !peek(1).newlineBefore &&
            (next == TokenKind::Identifier || next == TokenKind::NumberLiteral ||
             next == TokenKind::StringLiteral || next == TokenKind::TemplateWhole ||
             next == TokenKind::TemplateHead || next == TokenKind::KwNew ||
             next == TokenKind::KwFunction || next == TokenKind::KwThis ||
             next == TokenKind::KwNull || next == TokenKind::KwTrue ||
             next == TokenKind::KwFalse || next == TokenKind::KwUndefined ||
             next == TokenKind::LBrace);
        // `[` is deliberately not in the list: `await[0]` indexes a binding
        // named `await`, and `(` is a call of one — both stay programs.
        if (operandFollows) {
            error("unsupported construct: `await` outside an async function body");
            return nullptr;
        }
    }
    if (check(TokenKind::KwNew)) {
        auto ne = parseNew();
        lastOperandIsUnary_ = false;
        return ne;
    }
    if (typescript_ && check(TokenKind::Less) && peek(1).kind != TokenKind::JsxName &&
        peek(1).kind != TokenKind::Greater) {
        // TypeScript prefix type assertion `<Type>expr` (generic arrow
        // functions `<T>(x) => ...` were already matched at `parseAssign()`).
        // No JavaScript expression starts with `<`, so in a `.js` file this
        // stays the syntax error it is there.
        advance();
        if (!match(TokenKind::KwConst)) {
            if (!parseTypeAnnotation()) return nullptr;
        }
        if (!expectTypeGreater("'>' after type assertion")) return nullptr;
        return parseUnaryPrefix();
    }
    if (check(TokenKind::KwDelete)) {
        // A *UnaryExpression* operand, like every other prefix operator — but
        // one whose value is never taken: `delete o.k` reads no property.
        // Lowering dispatches on the operand's node kind, so the parser's only
        // job is to build it.
        const Token& kw = advance();
        auto operand = parseUnaryPrefix();
        if (!operand) return nullptr;
        // 13.5.1.1: in strict code the operand may not be an identifier
        // reference — there is no binding a `delete` could remove, and the
        // sloppy answer (`false`, or `true` for a var-less global) is exactly
        // the kind of quiet wrong answer the early error exists to prevent.
        // Parentheses do not help: the rule is stated over the expression the
        // parentheses CONTAIN, so `delete (x)` is the same error.
        if (strict_ && ast::exactAs<const Ident*>(operand.get())) {
            diags_.error({kw.span.begin, operand->span.end},
                         "strict mode: 'delete' of the unqualified identifier '" +
                             static_cast<const Ident*>(operand.get())->name +
                             "' is not allowed (ECMA-262 13.5.1.1)");
            return nullptr;
        }
        // 13.5.1.1: `delete o.#x` is a Syntax Error. A private element is not
        // a property and there is no [[Delete]] that could remove one — the
        // list an object carries them in has no removal step at all — so the
        // error is stated over the syntax rather than left to a run-time
        // answer that could not be right either way.
        if (const auto* mem = ast::exactAs<const MemberAccess*>(operand.get());
            mem && (mem->isPrivate || with_scope::isCallersReference(mem, with_scope::kPrivate))) {
            diags_.error({kw.span.begin, operand->span.end},
                         "'delete' of the private member '" + mem->property +
                             "' is a SyntaxError (ECMA-262 13.5.1.1): a private element cannot "
                             "be removed");
            return nullptr;
        }
        auto del = std::make_unique<Unary>();
        del->span = {kw.span.begin, operand->span.end};
        del->op = UnaryOp::Delete;
        del->operand = std::move(operand);
        lastOperandIsUnary_ = true;
        return del;
    }
    if (check(TokenKind::Ellipsis)) {
        // The three list positions that admit a spread parse it themselves,
        // because what it means there is "contribute several elements" and
        // only the list can do that. Reaching the operand parser means the
        // `...` is somewhere no list can absorb it.
        error("'...' is only allowed in an argument list, an array literal, an object "
              "literal, or a binding pattern");
        return nullptr;
    }
    // The six prefix operators that produce a *UnaryExpression*. One loop
    // over a table rather than six copies of the same five lines, which is
    // also what makes "this operand is a unary expression" one assignment
    // instead of six.
    static constexpr struct {
        TokenKind kind;
        UnaryOp op;
    } kPrefixOps[] = {
        {TokenKind::Bang, UnaryOp::Not},     {TokenKind::Minus, UnaryOp::Negate},
        {TokenKind::Plus, UnaryOp::Posate},  {TokenKind::Tilde, UnaryOp::BitNot},
        {TokenKind::KwTypeof, UnaryOp::TypeOf}, {TokenKind::KwVoid, UnaryOp::Void},
    };
    for (const auto& entry : kPrefixOps) {
        if (!check(entry.kind)) continue;
        advance();
        auto sub = parseUnaryPrefix();
        if (!sub) return nullptr;
        auto u = std::make_unique<Unary>();
        u->span = {t.span.begin, sub->span.end};
        u->op = entry.op;
        u->operand = std::move(sub);
        lastOperandIsUnary_ = true;
        return u;
    }
    if (check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) {
        const bool increments = advance().kind == TokenKind::PlusPlus;
        auto sub = parseUnaryPrefix();
        if (!sub) return nullptr;
        if (ast::containsOptionalLink(*sub)) {
            error("an optional chain is not a valid target for '++' or '--'");
            return nullptr;
        }
        // An update operator writes its operand, so 13.15.1's rule about
        // `eval` and `arguments` as targets covers it too (13.4.2.1).
        if (!checkStrictAssignmentTarget(*sub)) return nullptr;
        auto u = std::make_unique<Unary>();
        u->span = {t.span.begin, sub->span.end};
        u->op = increments ? UnaryOp::PreInc : UnaryOp::PreDec;
        u->operand = std::move(sub);
        lastOperandIsUnary_ = false;
        return u;
    }
    auto operandExpr = parseUnaryPostfix();
    lastOperandIsUnary_ = false;
    return operandExpr;
}

ExprPtr Parser::parseUnaryPostfix() {
    auto expr = parsePrimary();
    if (!expr) return nullptr;
    return parsePostfixOps(std::move(expr));
}

// One non-optional link of a *MemberExpression* — `.name` or `[expr]` —
// appended to `expr` in place, with the cursor on the `.` or `[`. There is
// one copy because two productions admit exactly these links: the general
// suffix chain below, and the callee of `new`, which is a MemberExpression
// and therefore takes `.` and `[` and stops at the `(` that is its own
// argument list (ECMA-262 13.3). Two copies would eventually disagree about
// what `new a.b[c]()` constructs. False on a diagnosed error.
bool Parser::parseMemberLink(ExprPtr& expr) {
    if (match(TokenKind::Dot)) {
        // `o.#x` — a private reference, which is a different mechanism and not
        // a property name (parser_class.cpp).
        if (check(TokenKind::PrivateName)) return parsePrivateMemberLink(expr, /*optional=*/false);
        const Token* member = expectPropertyName("property name");
        if (!member) return false;
        auto mem = std::make_unique<MemberAccess>();
        mem->span = {expr->span.begin, member->span.end};
        mem->object = std::move(expr);
        mem->property = std::string(member->text);
        expr = std::move(mem);
        return true;
    }
    advance();  // '['
    auto indexExpr = parseExpr();
    if (!indexExpr) return false;
    if (!expect(TokenKind::RBracket, "']' after index expression")) return false;
    auto idx = std::make_unique<IndexAccess>();
    idx->span = {expr->span.begin, peek().span.begin};
    idx->object = std::move(expr);
    idx->index = std::move(indexExpr);
    expr = std::move(idx);
    return true;
}

// The `.p` / `[i]` / `(args)` / `++` / `--` suffix loop, split out from
// parseUnaryPostfix so a `new` expression can be a receiver too: `new
// Point(1, 2).scale(3)` is one member call on a fresh object, and before
// this split parseNew returned straight to the caller, so the `.` after
// the constructor's argument list read as a syntax error.
ExprPtr Parser::parsePostfixOps(ExprPtr expr) {
    const InnerHeight inner(*this);
    for (bool linked = false;; linked = true) {
        if (linked && !growChain(innerHeight_)) return nullptr;
        innerHeight_ = 0;
        if (check(TokenKind::QuestionDot)) {
            // `?.` is one punctuator in front of THREE productions — `?.name`,
            // `?.[i]` and `?.(args)` — so which link follows is decided here
            // and not by a second `.`/`[`/`(` branch below. The node it builds
            // is the ordinary one with `optional` set: what differs is when the
            // link runs, not what it computes.
            advance();
            if (typescript_ && check(TokenKind::Less)) {
                tryConsumeTypeArgsForCall();
            }
            if (check(TokenKind::LBracket)) {
                advance();
                auto indexExpr = parseExpr();
                if (!indexExpr) return nullptr;
                if (!expect(TokenKind::RBracket, "']' after index expression")) return nullptr;
                auto idx = std::make_unique<IndexAccess>();
                idx->span = {expr->span.begin, peek().span.begin};
                idx->object = std::move(expr);
                idx->index = std::move(indexExpr);
                idx->optional = true;
                expr = std::move(idx);
                continue;
            }
            if (check(TokenKind::LParen)) {
                advance();
                auto call = std::make_unique<Call>();
                call->span.begin = expr->span.begin;
                call->callee = std::move(expr);
                call->optional = true;
                if (!parseArgumentList(call->args)) return nullptr;
                call->span.end = peek().span.begin;
                expr = std::move(call);
                continue;
            }
            if (check(TokenKind::TemplateWhole) || check(TokenKind::TemplateHead)) {
                // ECMA-262 13.3.9 has no OptionalChain production for a
                // template, precisely so that `a?.b`...`` cannot silently mean
                // "tag it, unless a is nullish".
                error("a tagged template may not be part of an optional chain");
                return nullptr;
            }
            if (check(TokenKind::PrivateName)) {
                if (!parsePrivateMemberLink(expr, /*optional=*/true)) return nullptr;
                continue;
            }
            const Token* member = expectPropertyName("property name after '?.'");
            if (!member) return nullptr;
            auto mem = std::make_unique<MemberAccess>();
            mem->span = {expr->span.begin, member->span.end};
            mem->object = std::move(expr);
            mem->property = std::string(member->text);
            mem->optional = true;
            expr = std::move(mem);
        } else if (check(TokenKind::Dot) || check(TokenKind::LBracket)) {
            if (!parseMemberLink(expr)) return nullptr;
        } else if (typescript_ && check(TokenKind::Bang) && !atLineBreak()) {
            // TypeScript postfix non-null assertion `expr!`
            advance();
            expr->span.end = previous().span.end;
        } else if (typescript_ && check(TokenKind::Less) && !atLineBreak() &&
                   tryConsumeTypeArgsForCall()) {
            // `f<T>(x)`. In JavaScript the same tokens are two comparisons —
            // `a < b > (c)` is `(a < b) > c` — so a `.js` file never asks.
            continue;
        } else if (check(TokenKind::LParen)) {
            advance();
            auto call = std::make_unique<Call>();
            call->span.begin = expr->span.begin;
            call->callee = std::move(expr);
            if (!parseArgumentList(call->args)) return nullptr;
            call->span.end = peek().span.begin;
            if (with_scope::namesEval(*call)) {
                callsEval_ = true;
                call->evalSite = evalSite();
            }
            expr = std::move(call);
        } else if (check(TokenKind::TemplateWhole) || check(TokenKind::TemplateHead)) {
            if (!expr->parenthesized && ast::containsOptionalLink(*expr)) {
                error("an optional chain may not be the tag of a template (ECMA-262 13.3.1.1)");
                return nullptr;
            }
            if (!parseTemplateLink(expr)) return nullptr;
        } else if ((check(TokenKind::PlusPlus) || check(TokenKind::MinusMinus)) &&
                   !atLineBreak() && ast::containsOptionalLink(*expr)) {
            // An UpdateExpression's operand must be a valid assignment target,
            // and ECMA-262 13.3.9 makes an OptionalChain none: `a?.b++` would
            // have to write a property the chain may have decided not to read.
            error("an optional chain is not a valid target for '++' or '--'");
            return nullptr;
        } else if (check(TokenKind::PlusPlus) && atLineBreak()) {
            // Postfix `++`/`--` are restricted productions: a line terminator
            // before the operator ends the statement, and the `++` belongs to
            // the next one as a PREFIX operator. `let e = d\n++d` leaves e at
            // d's old value and increments d — folding the two lines together
            // would be a silent wrong answer.
            break;
        } else if (match(TokenKind::PlusPlus)) {
            if (!checkStrictAssignmentTarget(*expr)) return nullptr;
            auto u = std::make_unique<Unary>();
            u->span = {expr->span.begin, peek().span.begin};
            u->op = UnaryOp::PostInc;
            u->operand = std::move(expr);
            expr = std::move(u);
        } else if (check(TokenKind::MinusMinus) && atLineBreak()) {
            break;
        } else if (match(TokenKind::MinusMinus)) {
            if (!checkStrictAssignmentTarget(*expr)) return nullptr;
            auto u = std::make_unique<Unary>();
            u->span = {expr->span.begin, peek().span.begin};
            u->op = UnaryOp::PostDec;
            u->operand = std::move(expr);
            expr = std::move(u);
        } else {
            break;
        }
    }
    return expr;
}

bool Parser::parseArgumentList(std::vector<ExprPtr>& args) {
    while (!check(TokenKind::RParen)) {
        // An *AssignmentExpression*, not an Expression: the commas here
        // separate arguments, and a comma OPERATOR would silently turn `f(a,
        // b)` into a one-argument call.
        //
        // A `...` argument contributes as many arguments as its source has,
        // which is a fact about the LIST and not about the expression, so the
        // list is what parses it.
        if (check(TokenKind::Ellipsis)) {
            const Token& dots = advance();
            auto spread = std::make_unique<SpreadElement>();
            spread->argument = parseAssign();
            if (!spread->argument) return false;
            spread->span = {dots.span.begin, spread->argument->span.end};
            args.push_back(std::move(spread));
        } else {
            auto arg = parseAssign();
            if (!arg) return false;
            args.push_back(std::move(arg));
        }
        if (!match(TokenKind::Comma)) break;
    }
    return expect(TokenKind::RParen, "')' after arguments") != nullptr;
}

// The *MemberExpression* a `new` constructs (ECMA-262 13.3.5). It is the
// suffix chain minus the call: the first `(` at this level is the `new`'s own
// ArgumentList, and that single omission is the whole of the grammar's
// grouping rules. `new a.b.c()` constructs `a.b.c` because `.b.c` are links
// here; `new a.b().c` constructs `a.b` and reads `.c` off the result because
// the `(` stopped this loop and `parseNew`'s trailing `parsePostfixOps`
// picked the `.c` up.
bool Parser::parseTemplateLink(ExprPtr& tag) {
    auto tmpl = parseTemplateLiteral(/*tagged=*/true);
    if (!tmpl) return false;
    auto tagged = std::make_unique<TaggedTemplate>();
    tagged->span = {tag->span.begin, tmpl->span.end};
    tagged->tag = std::move(tag);
    tagged->templateLit.reset(static_cast<TemplateLit*>(tmpl.release()));
    tag = std::move(tagged);
    return true;
}

ExprPtr Parser::parseNewCallee() {
    // `new NewExpression`: the operand of a `new` may itself be one, so
    // `new new F()()` constructs the result of `new F()`.
    if (check(TokenKind::KwNew)) return parseNewCore();
    // `super.k` is a MemberExpression and `super()` is not (13.3).
    if (check(TokenKind::KwSuper) && peek(1).kind == TokenKind::LParen) {
        error("`super()` may not be the callee of 'new'");
        return nullptr;
    }
    // ImportCall is a CallExpression, and so is what follows it (13.3).
    if (check(TokenKind::KwImport) && peek(1).kind == TokenKind::LParen) {
        error("`import()` may not be the callee of 'new'");
        return nullptr;
    }
    auto expr = parsePrimary();
    if (!expr) return nullptr;
    for (;;) {
        if (check(TokenKind::Dot) || check(TokenKind::LBracket)) {
            const uint32_t height = exprHeight_;
            if (!parseMemberLink(expr) || !growChain(height)) return nullptr;
            continue;
        }
        if (typescript_ && check(TokenKind::Bang) && !atLineBreak()) {
            advance();
            expr->span.end = previous().span.end;
            continue;
        }
        if (typescript_ && check(TokenKind::Less) && !atLineBreak() &&
            tryConsumeTypeArgsForCall()) {
            return expr;
        }
        // MemberExpression TemplateLiteral: the tag's result is constructed.
        if (check(TokenKind::TemplateWhole) || check(TokenKind::TemplateHead)) {
            if (!parseTemplateLink(expr)) return nullptr;
            continue;
        }
        if (check(TokenKind::QuestionDot)) {
            // ECMA-262 13.3 has no OptionalExpression under `new`, precisely
            // because the short circuit would have to produce something for
            // `new` to construct and there is no such value.
            error("an optional chain may not be the callee of 'new'");
            return nullptr;
        }
        return expr;
    }
}

// `new MemberExpression Arguments` and `new NewExpression`, WITHOUT the
// suffix chain that may follow. Split from `parseNew` because a nested `new`
// must not swallow the outer one's argument list: in `new new F()()` the
// second `()` belongs to the outer `new`, and running the suffix loop on the
// inner one would have made it a call on `new F()` instead.
ExprPtr Parser::parseNewCore() {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return nullptr;
    const Token& kw = advance();  // 'new'
    if (check(TokenKind::Dot)) {
        advance();  // '.'
        if (!peek().isWord("target")) {
            error("expected 'target' after 'new.'");
            return nullptr;
        }
        // (Eval code has its caller's, which parse/eval_code.h looks for, and
        // a file run by its path can be a CommonJS module's function.)
        if (!nameRules_.hasNewTarget && !evalCode_ && (classicScript_ || moduleCode_)) {
            error("new.target outside a function (ECMA-262 13.3.1.1)");
            return nullptr;
        }
        const Token& targetTok = advance();
        // A field's initializer and a static block are functions of their own,
        // called and never constructed (15.7.10, 15.7.11).
        if (nameRules_.argumentsBarred) {
            auto none = std::make_unique<ast::UndefinedLit>();
            none->span = {kw.span.begin, targetTok.span.end};
            return none;
        }
        auto nt = std::make_unique<NewTargetExpr>();
        nt->span = {kw.span.begin, targetTok.span.end};
        return nt;
    }
    auto callee = parseNewCallee();
    if (!callee) return nullptr;
    auto ne = std::make_unique<NewExpr>();
    ne->span.begin = kw.span.begin;
    ne->callee = std::move(callee);
    // `new Foo` without an argument list is the `new NewExpression`
    // production and means `new Foo()` (ECMA-262 13.3.5.1 passes an empty
    // argument list). Diagnosing it would be a false error on valid code.
    if (check(TokenKind::LParen)) {
        advance();  // '('
        if (!parseArgumentList(ne->args)) return nullptr;
    }
    ne->span.end = peek().span.begin;
    return ne;
}

ExprPtr Parser::parseNew() {
    auto ne = parseNewCore();
    if (!ne) return nullptr;
    return parsePostfixOps(std::move(ne));
}
ExprPtr Parser::parsePrimary() {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return nullptr;
    // The operand stands one above the tallest expression inside it.
    struct OperandHeight : InnerHeight {
        using InnerHeight::InnerHeight;
        ~OperandHeight() { p.exprHeight_ = p.innerHeight_ + 1; }
    } const operandHeight(*this);
    const Token& t = peek();
    switch (t.kind) {
        case TokenKind::NumberLiteral: {
            advance();
            // One token, two literal grammars. The suffix is what tells them
            // apart, and it decides the NODE rather than a field on one node:
            // `10n` and `10` denote values of different types.
            if (hasBigIntSuffix(t.text)) {
                auto lit = std::make_unique<BigIntLit>();
                lit->span = t.span;
                if (!decodeBigIntLiteral(t.text, t.span, lit->digits)) return nullptr;
                return lit;
            }
            auto lit = std::make_unique<NumberLit>();
            lit->span = t.span;
            if (!decodeNumericLiteral(t.text, t.span, lit->value)) return nullptr;
            return lit;
        }
        case TokenKind::StringLiteral: {
            advance();
            auto lit = std::make_unique<StringLit>();
            lit->span = t.span;
            lit->value = decodeStringLiteral(t.text.substr(1, t.text.size() - 2), t.span);
            return lit;
        }
        case TokenKind::TemplateWhole: {
            // No substitutions: lowered as a string literal. The token text
            // includes both backticks.
            advance();
            auto lit = std::make_unique<StringLit>();
            lit->span = t.span;
            lit->value = decodeStringLiteral(t.text.substr(1, t.text.size() - 2), t.span, /*isTemplate=*/true);
            return lit;
        }
        case TokenKind::TemplateHead:
            return parseTemplateLiteral();
        case TokenKind::RegExpLiteral:
            return parseRegExpLiteral();
        case TokenKind::KwTrue: {
            advance();
            auto lit = std::make_unique<BoolLit>();
            lit->span = t.span;
            lit->value = true;
            return lit;
        }
        case TokenKind::KwFalse: {
            advance();
            auto lit = std::make_unique<BoolLit>();
            lit->span = t.span;
            lit->value = false;
            return lit;
        }
        case TokenKind::KwNull: {
            advance();
            auto lit = std::make_unique<NullLit>();
            lit->span = t.span;
            return lit;
        }
        case TokenKind::KwUndefined: {
            advance();
            auto lit = std::make_unique<UndefinedLit>();
            lit->span = t.span;
            return lit;
        }
        case TokenKind::KwThis: {
            advance();
            // A module's own `this` is undefined (16.2.1.7.3.2 GetThisBinding).
            if (moduleCode_ && !nameRules_.hasNewTarget) {
                auto none = std::make_unique<UndefinedLit>();
                none->span = t.span;
                return none;
            }
            auto self = std::make_unique<ThisExpr>();
            self->span = t.span;
            return self;
        }
        case TokenKind::KwLet:
            if (strict_) {
                error("strict mode: 'let' is a reserved word and may not be used as an identifier "
                      "(ECMA-262 12.7.2)");
                return nullptr;
            }
            [[fallthrough]];
        case TokenKind::Identifier:
        case TokenKind::KwOf: {
            // `async function () {}` in expression position. Ahead of the
            // generic identifier so `async` stays one everywhere else — the
            // newline rule inside the test is what keeps `async\nfunction`
            // reading as the identifier `async` and then a declaration.
            if (asyncModifiesFunction()) return parseAsyncFunctionExpr();
            if (!checkIdentifierName(t.text, t.span)) return nullptr;
            advance();
            auto ident = std::make_unique<Ident>();
            ident->span = t.span;
            ident->name = std::string(t.text);
            return ident;
        }
        case TokenKind::LParen: {
            advance();
            const bool savedInThen = inConditionalThen_;
            inConditionalThen_ = false;
            auto inner = parseExpr();
            inConditionalThen_ = savedInThen;
            if (!inner) return nullptr;
            if (!expect(TokenKind::RParen, "')'")) return nullptr;
            // The parentheses are not a node — they change nothing about
            // what the expression computes — but two of the spec's rules are
            // stated over the unparenthesized form, so the fact is recorded
            // on the expression they wrapped (see ast::Expr).
            inner->parenthesized = true;
            return inner;
        }
        case TokenKind::LBrace:
            return parseObjectLit();
        case TokenKind::LBracket:
            return parseArrayLit();
        case TokenKind::KwFunction:
            return parseFunctionExpr();
        // A ClassExpression is a PrimaryExpression (13.2), so it is what a
        // `new` constructs too: `new class extends Base { … }()`.
        case TokenKind::KwClass:
            return parseClassExpr();
        case TokenKind::At:
            return parseClassDecorators(/*allowExport=*/false) ? parseClassExpr() : nullptr;
        // An element, `<div>` or `<>`: only the lexer of a JSX file makes a
        // JsxName, and nothing else that starts an operand with `<` is left.
        case TokenKind::Less:
            if (peek(1).kind == TokenKind::JsxName || peek(1).kind == TokenKind::Greater) {
                return parseJsxElement();
            }
            error("expected expression");
            return nullptr;
        // The two `import` forms that are EXPRESSIONS rather than declarations
        // (ECMA-262 13.3.10 and 13.3.12). Neither reaches the statement
        // production, so naming them there is not enough — an `import(...)` in
        // an initializer landed on "expected expression", which names nothing.
        case TokenKind::KwImport: {
            const Token& kw = advance();
            if (check(TokenKind::LParen)) {
                advance();  // '('
                return parseImportCallTail(kw.span);
            } else if (check(TokenKind::Dot)) {
                // 13.3.12 ImportMeta, and it is spelled out by the grammar
                // rather than parsed as a member access: `import` is a keyword,
                // so there is no binding for `.meta` to read off. Nothing else
                // may follow the dot.
                advance();  // '.'
                if (!peek().isWord("meta")) {
                    error("expected 'meta' after 'import.'");
                    return nullptr;
                }
                if (classicScript_ || evalCode_) {
                    error("import.meta outside a module (ECMA-262 13.3.12.1)");
                    return nullptr;
                }
                const Token& metaTok = advance();
                auto meta = std::make_unique<ImportMetaExpr>();
                meta->span = {kw.span.begin, metaTok.span.end, kw.span.file};
                return meta;
            } else {
                error("an import declaration may only appear at the top level of a module");
            }
            return nullptr;
        }
        case TokenKind::KwSuper:
            return parseSuper();
        // 13.10.1's RelationalExpression : PrivateIdentifier `in` ShiftExpression
        // is the one production where a private name stands where an expression
        // would. It is admitted here rather than at the `in` rung because the
        // operand is parsed before the operator is seen; what makes it legal is
        // the `in` that follows, which the handler checks.
        // An operator that binds tighter than `in` cannot take it.
        case TokenKind::PrivateName:
            error("a private name may only be the whole left side of 'in' (ECMA-262 13.10)");
            return nullptr;
        default:
            error("expected expression");
            return nullptr;
    }
}

}  // namespace bronze
