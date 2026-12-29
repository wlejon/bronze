// The token cursor, the module entry point, and one method per statement
// production. Expressions are parser_expr.cpp.

#include <unordered_set>
#include <utility>

#include "ast/assigned.h"
#include "ast/ast.h"
#include "ast/queries.h"
#include "parse/mapped_arguments.h"
#include "parse/parser.h"
#include "parse/parser_ts_rewrite.h"
#include "parse/rebindable.h"
#include "parse/redeclarations.h"
#include "parse/with_scope.h"

namespace bronze {

using namespace ast;

const Token& Parser::peek(size_t ahead) const {
    const size_t idx = pos_ + ahead;
    return idx < tokens_.size() ? tokens_[idx] : tokens_.back();  // back() is EOF
}

const Token& Parser::advance() {
    const Token& t = peek();
    if (pos_ + 1 < tokens_.size()) ++pos_;
    return t;
}

bool Parser::match(TokenKind kind) {
    if (!check(kind)) return false;
    advance();
    return true;
}

bool Parser::letIsName(StatementPosition position) const {
    if (!check(TokenKind::KwLet) || strict_) return false;
    const Token& next = peek(1);
    switch (next.kind) {
        case TokenKind::LBracket:
            return false;
        case TokenKind::Identifier:
        case TokenKind::EscapedKeyword:
        case TokenKind::KwLet:
        case TokenKind::KwOf:
        case TokenKind::KwUndefined:
        case TokenKind::LBrace:
            // Where a declaration may not stand, a line break ends the name.
            return position != StatementPosition::List && next.newlineBefore;
        default:
            return true;
    }
}

const Token* Parser::expect(TokenKind kind, const char* what) {
    if (kind == TokenKind::Identifier && check(TokenKind::KwLet) && !strict_) return &advance();
    if (check(kind) || (kind == TokenKind::Identifier && check(TokenKind::KwOf))) return &advance();
    // `undefined` is an identifier, not a reserved word: only the global
    // property is read-only, so a parameter, a variable, a catch binding or a
    // function may be named it (jQuery's `function (window, undefined)`).
    // A reference still parses as the literal; bindUndefinedReferences turns
    // the ones such a binding shadows back into references to it.
    if (kind == TokenKind::Identifier && check(TokenKind::KwUndefined)) {
        bindsUndefined_ = true;
        return &advance();
    }
    std::string msg = std::string("expected ") + what + ", got '" +
                      std::string(peek().text.empty() ? tokenKindName(peek().kind) : peek().text) + "'";
    diags_.error(peek().span, msg);
    return nullptr;
}

// The reserved words are a contiguous run of the enum, kept alphabetical in
// token.h between the template pieces and the punctuation — so membership is
// a range test rather than a switch that a new keyword could be forgotten
// from.
bool Parser::isIdentifierName(TokenKind kind) {
    return kind == TokenKind::Identifier || kind == TokenKind::EscapedKeyword ||
           (kind >= TokenKind::KwBreak && kind <= TokenKind::KwWhile);
}

const Token* Parser::expectPropertyName(const char* what) {
    if (isIdentifierName(peek().kind)) return &advance();
    return expect(TokenKind::Identifier, what);
}

void Parser::error(const char* message) { diags_.error(peek().span, message); }

// ECMA-262 12.10. A missing semicolon is supplied when the token that would
// have followed it is on a later line, closes the enclosing block, or is the
// end of input — and only then. `foo bar` on one line stays the error it was.
//
// Nothing here inspects what the expression grammar already ate: the rule is
// about the *offending token*, which is the token this is looking at, so
// `const c = 1\n+ 2` gets no semicolon after `1` — parseExpr consumed the
// `+ 2` before reaching here, which is exactly what the spec describes and
// why ASI cannot be implemented in the lexer.
bool Parser::consumeSemicolon(const char* what) {
    if (match(TokenKind::Semicolon)) return true;
    if (atLineBreak() || check(TokenKind::RBrace) || check(TokenKind::EndOfFile)) return true;
    std::string msg = std::string("expected ';' after ") + what + ", got '" +
                      std::string(peek().text.empty() ? tokenKindName(peek().kind) : peek().text) + "'";
    diags_.error(peek().span, msg);
    return false;
}

bool Parser::isTypeScriptPath(std::string_view path) {
    auto endsWith = [&](std::string_view suffix) {
        return path.size() >= suffix.size() &&
               path.substr(path.size() - suffix.size()) == suffix;
    };
    return endsWith(".ts") || endsWith(".tsx") || endsWith(".mts") || endsWith(".cts");
}

std::unique_ptr<Module> Parser::parseModule(std::string name, bool forceStrict) {
    auto mod = std::make_unique<Module>();
    typescript_ = typescript_ || isTypeScriptPath(name);
    mod->name = std::move(name);
    currentModule_ = mod.get();
    typeScopes_.assign(1, mod->rootTypeScope());
    // 11.2.2 first, because it is not a property of the text: module code is
    // strict whether or not it says so, and the caller is the only thing that
    // knows this file is module code.
    moduleCode_ = forceStrict && !scriptGoal_;
    if (forceStrict || (evalCode_ && with_scope::isStrictScope(*evalCode_))) strict_ = true;
    // The Script's own Directive Prologue, read before the first statement so
    // that every early error below is decided in the mode the file asked for.
    if (prologueSelectsStrict()) strict_ = true;
    nameRules_.callersSuper = evalCaller_.superMember;
    nameRules_.callersSuperCall = evalCaller_.superCall;
    nameRules_.argumentsBarred = evalCaller_.argumentsBarred;
    mod->strict = strict_;
    while (!check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
        // The one position ECMA-262 16.2 allows an `import` or an `export`.
        // The flag is cleared by parseStatement itself, so every nested
        // production this reaches sees false.
        // (Eval code is a Script, which has neither.)
        atModuleTopLevel_ = !evalCode_;
        const size_t before = mod->body.size();
        if (!parseStatement(mod->body)) break;
        // A classic script's marker: the next script starts here, sloppy
        // unless its own prologue (or the unit being module code) says
        // otherwise, and that is decided before its first statement.
        if (!classicScriptMarker_.empty() && mod->body.size() == before + 1 &&
            isClassicScriptMarker(mod->body.back().get())) {
            strict_ = forceStrict || prologueSelectsStrict();
            mod->scriptStrictness.emplace_back(mod->body.back().get(), strict_);
        }
    }
    currentModule_ = nullptr;
    typeScopes_.clear();
    if (diags_.hasErrors()) return nullptr;
    if (!check(TokenKind::EndOfFile)) {
        error("unconsumed input after last declaration");
        return nullptr;
    }
    // (TypeScript merges declarations, by rules its own compiler checks.)
    const bool namesAreOpen = classicScript_ || withOrdinal_ > 0 || callsEval_ || evalCode_;
    if (!typescript_ && !checkRedeclarations(*mod, moduleCode_, namesAreOpen, diags_)) return nullptr;
    if (!typescript_ && !keepsAsWritten_) linkArgumentsToParameters(*mod);
    if (bindsUndefined_ && !ts_rewrite::bindUndefinedReferences(mod->body, diags_)) return nullptr;
    mod->classicScript = classicScript_;
    mod->evalCode = evalCode_;
    mod->hasOpenNames = withOrdinal_ > 0 || callsEval_ || evalCode_;
    if (!mod->hasOpenNames) {
        if (!keepsAsWritten_) rebindableFunctionsToVars(mod->body);
    } else if (!keepsOpenNames_) {
        with_scope::resolveNames(*mod, fileId_, diags_);
        if (diags_.hasErrors()) return nullptr;
    }
    insertDecoratorImport(*mod);
    insertJsxImports(*mod);
    return mod;
}

bool Parser::isClassicScriptMarker(const ast::Stmt* s) const {
    const auto* es = ast::exactAs<const ast::ExprStmt*>(s);
    if (!es) return false;
    const auto* b = ast::exactAs<const ast::Binary*>(es->expr.get());
    if (!b || b->op != ast::BinaryOp::Assign) return false;
    const auto* m = ast::exactAs<const ast::MemberAccess*>(b->lhs.get());
    if (!m || m->property != classicScriptMarker_) return false;
    const auto* g = ast::exactAs<const ast::Ident*>(m->object.get());
    return g && g->name == "globalThis";
}

std::vector<StmtPtr> Parser::parseBlockOrSingleStmt(StatementPosition position) {
    if (check(TokenKind::LBrace)) {
        return parseBlock();
    }
    std::vector<StmtPtr> res;
    const StatementPosition saved = std::exchange(statementPosition_, position);
    parseStatement(res);
    statementPosition_ = saved;
    return res;
}

// A Statement is not a Declaration (ECMA-262 14): the body of an `if`, of a
// loop or of a `with`, and what a label fronts, may be the one and not the
// other. The exception is sloppy code's, for a plain function in the branch of
// an `if` (B.3.3) or after a label that is in a list itself (B.3.1).
bool Parser::checkSingleStatement(StatementPosition position) {
    if (position == StatementPosition::List) return true;
    const char* what = nullptr;
    if (check(TokenKind::KwClass)) {
        what = "a class";
    } else if (check(TokenKind::KwConst) || (check(TokenKind::KwLet) && !letIsName(position))) {
        what = "a lexical";
    } else if (asyncModifiesFunction()) {
        what = "an async function";
    } else if (check(TokenKind::KwFunction)) {
        if (peek(1).kind == TokenKind::Star) what = "a generator";
        else if (strict_ || position == StatementPosition::Body) what = "a function";
    }
    if (!what) return true;
    error((std::string(what) + " declaration may not be the body of another statement (ECMA-262 14)").c_str());
    return false;
}

namespace {
// One statement appended, or a diagnosed failure. The productions that
// really do yield exactly one node all end this way.
bool one(std::vector<StmtPtr>& out, StmtPtr stmt) {
    if (!stmt) return false;
    out.push_back(std::move(stmt));
    return true;
}
}  // namespace

bool Parser::parseStatement(std::vector<StmtPtr>& out) {
    DepthGuard depthGuard(*this);
    if (!depthGuard) return false;
    const bool atModuleTop = atModuleTopLevel_;
    atModuleTopLevel_ = false;
    const bool atNamespaceTop = atNamespaceTopLevel_;
    atNamespaceTopLevel_ = false;
    const StatementPosition position = std::exchange(statementPosition_, StatementPosition::List);
    const bool inSingle = position != StatementPosition::List;
    if (!checkSingleStatement(position)) return false;
    const bool inSwitch = inSwitchClause_;
    inSwitchClause_ = false;
    // ECMA-262 14.4: `;` on its own is the EmptyStatement, which evaluates to
    // empty and does nothing. It contributes no node — there is nothing for a
    // node to say — which is why this appends to a list instead of returning
    // one. It still CONSUMES the semicolon, so the caller's loop makes
    // progress and no input is silently dropped.
    if (match(TokenKind::Semicolon)) return true;

    // `import` and `export` are ModuleItems (ECMA-262 16.2), not statements:
    // they are legal directly in a module body and nowhere else. A nested one
    // is a syntax error rather than something the linker later has to decide
    // the meaning of, because there is no meaning to decide — a binding
    // introduced into a block would be visible to nothing outside it.
    // `import(` is a dynamic import and `import.` is the `import.meta`
    // meta-property (13.3.12); both are EXPRESSIONS and legal anywhere an
    // expression is, so neither may be routed to the ModuleItem parser — a
    // nested `import.meta.url` was reported as a misplaced import declaration
    // before this second exclusion.
    if (check(TokenKind::At)) {
        if (!parseClassDecorators(/*allowExport=*/atModuleTop)) return false;
        if (check(TokenKind::KwExport)) return parseExportDecl(out);
        if (isAbstractClassDeclStart()) advance();  // 'abstract'
        return one(out, parseClass());
    }
    if (check(TokenKind::KwExport) ||
        (check(TokenKind::KwImport) && peek(1).kind != TokenKind::LParen &&
         peek(1).kind != TokenKind::Dot)) {
        if (!atModuleTop) {
            error("an import or export declaration may only appear at the top level of a module");
            return false;
        }
        return check(TokenKind::KwExport) ? parseExportDecl(out) : parseImportDecl(out);
    }
    if (check(TokenKind::KwFunction)) {
        // ECMA-262 14.1: a function declaration written anywhere but directly
        // in a script or function body is a LEXICAL declaration of its block —
        // bound and initialized when the block is entered (14.2.2, so a call
        // above the declaration works and there is no dead zone) and visible
        // nowhere else. That is exactly what `Lowerer::lowerStmtList` does with
        // every statement list it is handed, and a block is one, so the
        // position needs no distinguishing here and none is made.
        //
        // The `var` sloppy code gives the name as well (B.3.2) is written into
        // the finished tree (block_functions.h).
        lastFunctionWasOverload_ = false;
        auto fn = parseFunctionDecl(/*isExported=*/false);
        if (!fn) return lastFunctionWasOverload_;
        return one(out, std::move(fn));
    }
    // `async function f() {}` — a HoistableDeclaration like the plain form
    // above and scoped by the same rule. The newline test inside
    // `asyncModifiesFunction` is the ASI discipline: `async\nfunction`
    // is the expression statement `async;` and then a declaration, so it
    // falls through to the expression path below on purpose.
    if (asyncModifiesFunction()) {
        lastFunctionWasOverload_ = false;
        auto fn = parseAsyncFunctionDecl(/*isExported=*/false);
        if (!fn) return lastFunctionWasOverload_;
        return one(out, std::move(fn));
    }
    if (isDeclareStmtStart()) return parseDeclareStmt();
    if (isTypeAliasDeclStart()) return parseTypeAliasDecl();
    if (isInterfaceDeclStart()) return parseInterfaceDecl();
    if (isEnumDeclStart()) return parseEnumDecl(out);
    if (isNamespaceDeclStart()) {
        // TypeScript allows a namespace only where its object can be one
        // binding of the enclosing scope that every merged declaration of it
        // shares: the top level of a module or of another namespace.
        if (!atModuleTop && !atNamespaceTop) {
            error("a namespace declaration is only allowed at the top level of a module or a "
                  "namespace");
            return false;
        }
        return parseNamespaceDecl(out);
    }
    if (isAbstractClassDeclStart()) {
        advance();  // 'abstract'
        return one(out, parseClass());
    }
    if (check(TokenKind::KwConst) || check(TokenKind::KwVar) ||
        (check(TokenKind::KwLet) && !letIsName(position))) {
        return parseVarDecl(out);
    }
    if (isAwaitUsingDeclStart() || isUsingDeclStart()) {
        const bool isAwaitUsing = isAwaitUsingDeclStart();
        if (inSingle) {
            error(isAwaitUsing ? "'await using' declaration is not allowed in a single-statement context"
                               : "'using' declaration is not allowed in a single-statement context");
            return false;
        }
        if (inSwitch) {
            error(isAwaitUsing ? "'await using' declaration is not allowed directly in a switch case clause"
                               : "'using' declaration is not allowed directly in a switch case clause");
            return false;
        }
        return parseUsingDecl(out, isAwaitUsing, /*isStatement=*/true);
    }
    if (check(TokenKind::KwReturn)) return one(out, parseReturn());
    if (check(TokenKind::KwIf)) return one(out, parseIf());
    if (check(TokenKind::KwWhile)) return one(out, parseWhile());
    if (check(TokenKind::KwDo)) return one(out, parseDoWhile());
    if (check(TokenKind::KwFor)) return one(out, parseFor());
    if (check(TokenKind::KwBreak)) return one(out, parseBreak());
    if (check(TokenKind::KwContinue)) return one(out, parseContinue());
    if (check(TokenKind::KwDebugger)) {
        const Token& kw = advance();
        consumeSemicolon("debugger");
        auto stmt = std::make_unique<DebuggerStmt>();
        stmt->span = kw.span;
        return one(out, std::move(stmt));
    }
    if (check(TokenKind::KwSwitch)) return one(out, parseSwitch());
    if (check(TokenKind::KwClass)) return one(out, parseClass());
    if (check(TokenKind::KwTry)) return one(out, parseTry());
    if (check(TokenKind::KwThrow)) return one(out, parseThrow());
    if (check(TokenKind::LBrace)) {
        auto blockSpan = peek().span;
        auto stmts = parseBlock();
        auto blk = std::make_unique<BlockStmt>();
        blk->span = blockSpan;
        blk->stmts = std::move(stmts);
        return one(out, std::move(blk));
    }
    if (peek().isWord("with") && peek(1).kind == TokenKind::LParen) {
        return one(out, parseWith());
    }
    // `name:` at the head of a statement is a label and can be nothing else —
    // no expression statement begins with an identifier followed by a colon,
    // which is why one token of lookahead settles it (ECMA-262 14.13).
    if ((check(TokenKind::Identifier) || check(TokenKind::KwOf) || (check(TokenKind::KwLet) && !strict_)) &&
        peek(1).kind == TokenKind::Colon) {
        return one(out, parseLabeled(position));
    }

    auto expr = parseExpr();
    if (!expr) return false;
    if (!consumeSemicolon("expression statement")) return false;
    auto stmt = std::make_unique<ExprStmt>();
    stmt->span = expr->span;
    stmt->expr = std::move(expr);
    return one(out, std::move(stmt));
}

std::vector<StmtPtr> Parser::parseBlock() {
    // A type declared in a block is visible in that block only.
    TypeScopeGuard typeScope(*this);
    std::vector<StmtPtr> body;
    if (!expect(TokenKind::LBrace, "'{'")) return body;
    while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
        if (!parseStatement(body)) return body;
    }
    expect(TokenKind::RBrace, "'}' to close block");
    return body;
}

// `let a = 1, b = 2, c` — a BindingList, which is one declaration keyword and
// several bindings (ECMA-262 14.3.1). Each declarator becomes its own
// `VarDecl` so that everything downstream — hoisting, capture analysis,
// inference, lowering — keeps seeing the one shape it already understands.
//
// They are appended to the enclosing statement list rather than wrapped in a
// `BlockStmt`: a block introduces a scope, and these bindings belong to the
// scope the declaration is written in. Wrapping them would make `let a = 1,
// b = 2` declare nothing visible to the next line.
//
// The declarators are evaluated left to right, and each initializer is an
// *AssignmentExpression*, so a comma ends the initializer rather than
// continuing it — the same rule that keeps `f(a, b)` a two-argument call.
bool Parser::parseVarDecl(std::vector<StmtPtr>& out, bool isStatement) {
    const Token& kw = advance();  // const | let | var
    const bool isConst = kw.kind == TokenKind::KwConst;
    const bool isVar = kw.kind == TokenKind::KwVar;

    bool first = true;
    for (;;) {
        // The first declarator's span starts at the keyword, as it did when a
        // declaration was always one binding; a later one starts at its name,
        // which is the only text that is its own.
        const uint32_t declBegin = first ? kw.span.begin : peek().span.begin;
        auto decl = std::make_unique<VarDecl>();
        decl->span.begin = declBegin;
        decl->isConst = isConst;
        decl->isVar = isVar;

        const bool isPattern = check(TokenKind::LBracket) || check(TokenKind::LBrace);
        if (isPattern) {
            decl->pattern = parsePattern();
            if (!decl->pattern) return false;
        } else {
            const Token* name = expect(TokenKind::Identifier, "variable name");
            if (!name) return false;
            if (!checkBindingName(name->text, name->span, "variable")) return false;
            if (!isVar && name->text == "let") {
                diags_.error(name->span, "'let' may not be the name of a let or const (ECMA-262 14.3.1.1)");
                return false;
            }
            decl->name = std::string(name->text);
        }

        // TypeScript's definite assignment assertion, `let x!: T`. Only with
        // the annotation after it and on the same line: `let x` and a `!` on
        // the next line is `let x; !…` by ASI in either grammar.
        if (typescript_ && !isPattern && check(TokenKind::Bang) && !atLineBreak() &&
            peek(1).kind == TokenKind::Colon) {
            advance();
        }
        if (match(TokenKind::Colon)) decl->typeAnnotation = parseTypeAnnotation();
        if (match(TokenKind::Assign)) {
            decl->init = parseAssign();
            if (!decl->init) return false;
        } else if (isPattern) {
            // ECMA-262 14.3.1: a BindingPattern declarator always has an
            // Initializer, for every declaration keyword. There is nothing
            // for `let [a, b];` to destructure.
            error("a destructuring declaration requires an initializer");
            return false;
        } else if (isConst) {
            error("'const' declaration requires an initializer");
            return false;
        }
        decl->span.end = peek().span.begin;
        out.push_back(std::move(decl));
        first = false;
        if (!match(TokenKind::Comma)) break;
    }

    // One terminator for the whole list, whichever kind this position takes.
    return isStatement ? consumeSemicolon("declaration")
                       : expect(TokenKind::Semicolon, "';' after for init") != nullptr;
}

StmtPtr Parser::parseReturn() {
    const Token& kw = advance();
    // A script, a module or eval code has nothing to return from. (A file run
    // by its path may: it can be a CommonJS module, whose code is a function.)
    if (nameRules_.returnBarred ||
        (functionDepth_ == 0 && (classicScript_ || moduleCode_ || evalCode_))) {
        diags_.error(kw.span, "'return' outside a function (ECMA-262 14.10)");
        return nullptr;
    }
    auto ret = std::make_unique<ReturnStmt>();
    ret->span = kw.span;
    // `return` is a restricted production: a line terminator after it ends the
    // statement, so `return\n  value` returns undefined and the value becomes
    // dead code. The most famous consequence of ASI, and one bronze must
    // reproduce rather than improve on.
    if (!check(TokenKind::Semicolon) && !check(TokenKind::RBrace) &&
        !check(TokenKind::EndOfFile) && !atLineBreak()) {
        ret->value = parseExpr();
        if (!ret->value) return nullptr;
    }
    if (!consumeSemicolon("return")) return nullptr;
    return ret;
}

StmtPtr Parser::parseIf() {
    const Token& kw = advance();
    auto stmt = std::make_unique<IfStmt>();
    stmt->span = kw.span;
    if (!expect(TokenKind::LParen, "'(' after 'if'")) return nullptr;
    stmt->condition = parseExpr();
    if (!stmt->condition) return nullptr;
    if (!expect(TokenKind::RParen, "')' after condition")) return nullptr;
    stmt->thenBody = parseBlockOrSingleStmt(StatementPosition::IfBranch);
    if (match(TokenKind::KwElse)) stmt->elseBody = parseBlockOrSingleStmt(StatementPosition::IfBranch);
    return stmt;
}

StmtPtr Parser::parseWhile() {
    const Token& kw = advance();
    auto stmt = std::make_unique<WhileStmt>();
    stmt->span = kw.span;
    if (!expect(TokenKind::LParen, "'(' after 'while'")) return nullptr;
    stmt->condition = parseExpr();
    if (!stmt->condition) return nullptr;
    if (!expect(TokenKind::RParen, "')' after condition")) return nullptr;
    stmt->body = parseBlockOrSingleStmt();
    return stmt;
}

StmtPtr Parser::parseDoWhile() {
    const Token& kw = advance();
    auto stmt = std::make_unique<DoWhileStmt>();
    stmt->span = kw.span;
    stmt->body = parseBlockOrSingleStmt();
    if (!expect(TokenKind::KwWhile, "'while' after 'do' body")) return nullptr;
    if (!expect(TokenKind::LParen, "'(' after 'while'")) return nullptr;
    stmt->condition = parseExpr();
    if (!stmt->condition) return nullptr;
    if (!expect(TokenKind::RParen, "')' after condition")) return nullptr;
    match(TokenKind::Semicolon);
    return stmt;
}

StmtPtr Parser::parseBreak() {
    const Token& kw = advance();
    auto stmt = std::make_unique<BreakStmt>();
    stmt->span = kw.span;
    // Restricted, like `return`: the identifier on the next line is the next
    // statement, not this one's label.
    if ((check(TokenKind::Identifier) || check(TokenKind::KwOf)) && !atLineBreak()) {
        if (!checkLabelName(peek())) return nullptr;
        stmt->label = std::string(advance().text);
    }
    consumeSemicolon("break");
    return stmt;
}

StmtPtr Parser::parseContinue() {
    const Token& kw = advance();
    auto stmt = std::make_unique<ContinueStmt>();
    stmt->span = kw.span;
    if ((check(TokenKind::Identifier) || check(TokenKind::KwOf)) && !atLineBreak()) {
        if (!checkLabelName(peek())) return nullptr;
        stmt->label = std::string(advance().text);
    }
    consumeSemicolon("continue");
    return stmt;
}

StmtPtr Parser::parseSwitch() {
    const Token& kw = advance();
    auto stmt = std::make_unique<SwitchStmt>();
    stmt->span = kw.span;
    if (!expect(TokenKind::LParen, "'(' after 'switch'")) return nullptr;
    stmt->discriminant = parseExpr();
    if (!stmt->discriminant) return nullptr;
    if (!expect(TokenKind::RParen, "')' after the switch discriminant")) return nullptr;
    if (!expect(TokenKind::LBrace, "'{' to open the switch body")) return nullptr;

    bool sawDefault = false;
    while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
        SwitchCase clause;
        clause.span = peek().span;
        if (match(TokenKind::KwCase)) {
            // A CaseClause's Expression is an *Expression*, comma operator
            // and all: the colon ends it, so nothing here has to stop at a
            // comma the way an argument list does.
            //
            // The colon that ends it is the same hazard a conditional's is:
            // `case (a): b => 1` is the clause `(a)` and then a statement, not
            // an arrow with a return type, so it is parsed under the same flag.
            const bool savedInThen = inConditionalThen_;
            inConditionalThen_ = true;
            clause.test = parseExpr();
            inConditionalThen_ = savedInThen;
            if (!clause.test) return nullptr;
        } else if (match(TokenKind::KwDefault)) {
            // ECMA-262 14.12.1 splits a CaseBlock at the DefaultClause, so
            // there is room in the grammar for exactly one however the clauses
            // are ordered.
            if (sawDefault) {
                error("a switch may have only one 'default' clause");
                return nullptr;
            }
            sawDefault = true;
        } else {
            error("expected 'case' or 'default' in a switch body");
            return nullptr;
        }
        if (!expect(TokenKind::Colon, "':' after a switch case label")) return nullptr;
        // A clause holds a StatementList and not a Block: it has no braces of
        // its own, so it ends where the next clause begins. That is what makes
        // fallthrough the default rather than a feature — there is nothing
        // between one clause's last statement and the next clause's first.
        while (!check(TokenKind::KwCase) && !check(TokenKind::KwDefault) &&
               !check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) &&
               !diags_.hasErrors()) {
            inSwitchClause_ = true;
            if (!parseStatement(clause.body)) return nullptr;
        }
        clause.span.end = peek().span.begin;
        stmt->cases.push_back(std::move(clause));
    }
    if (!expect(TokenKind::RBrace, "'}' to close the switch body")) return nullptr;
    stmt->span.end = peek().span.begin;
    return stmt;
}

StmtPtr Parser::parseLabeled(StatementPosition position) {
    const Token& name = advance();
    if (!checkLabelName(name)) return nullptr;
    advance();  // ':'
    auto stmt = std::make_unique<LabeledStmt>();
    stmt->span = name.span;
    stmt->label = std::string(name.text);

    // ECMA-262 14.13.1 makes a labelled lexical declaration an early error,
    // and for a reason worth restating: the label would name a jump target
    // into the middle of a binding's initialization.
    if (check(TokenKind::KwConst) || (check(TokenKind::KwLet) && !letIsName(StatementPosition::Labelled)) ||
        check(TokenKind::KwClass) || isUsingDeclStart() || isAwaitUsingDeclStart()) {
        error("a label may not front a declaration");
        return nullptr;
    }
    // A label may stand before a sloppy function where the function could
    // stand without it, and names nothing a jump could reach: the function is
    // the statement.
    const bool inList = position == StatementPosition::List || position == StatementPosition::Labelled;
    statementPosition_ = inList ? StatementPosition::Labelled : StatementPosition::Body;
    std::vector<StmtPtr> body;
    if (!parseStatement(body)) return nullptr;
    if (body.size() == 1 && ast::exactAs<const FunctionDecl*>(body[0].get())) return std::move(body[0]);
    if (body.size() != 1) {
        // The empty statement contributes no node, and a `var` list several,
        // which declare the same names from inside a block.
        auto block = std::make_unique<BlockStmt>();
        block->span = {name.span.begin, previous().span.end};
        block->stmts = std::move(body);
        stmt->span.end = block->span.end;
        stmt->body = std::move(block);
        return stmt;
    }
    stmt->body = std::move(body[0]);
    stmt->span.end = stmt->body->span.end;
    return stmt;
}

StmtPtr Parser::parseTry() {
    const Token& kw = advance();
    auto stmt = std::make_unique<TryStmt>();
    stmt->span = kw.span;
    if (!check(TokenKind::LBrace)) {
        error("'{' to open a try block");
        return nullptr;
    }
    stmt->body = parseBlock();
    if (diags_.hasErrors()) return nullptr;

    if (match(TokenKind::KwCatch)) {
        stmt->hasCatch = true;
        // `catch { }` with no parameter is ES2019's optional catch binding,
        // and it is not a degenerate case to tolerate: it is the spelling for
        // "I do not care what was thrown", which is common enough that the
        // grammar grew a production for it.
        if (match(TokenKind::LParen)) {
            stmt->hasCatchParam = true;
            if (check(TokenKind::LBracket) || check(TokenKind::LBrace)) {
                // 14.15.1's CatchParameter is a BindingIdentifier or a
                // BindingPattern, so everything binding patterns support
                // applies unchanged — including an element default and a rest
                // element, both of which a BindingPattern admits wherever it
                // appears. Only a default on the parameter ITSELF is excluded,
                // and the grammar excludes it: there is no `=` to reach after
                // the pattern closes.
                stmt->catchPattern = parsePattern();
                if (!stmt->catchPattern) return nullptr;
            } else {
                const Token* name = expect(TokenKind::Identifier, "a catch parameter name");
                if (!name) return nullptr;
                if (!checkBindingName(name->text, name->span, "catch parameter")) {
                    return nullptr;
                }
                stmt->catchName = std::string(name->text);
            }
            if (match(TokenKind::Colon)) parseTypeAnnotation();
            if (!expect(TokenKind::RParen, "')' after a catch parameter")) return nullptr;
        }
        if (!check(TokenKind::LBrace)) {
            error("'{' to open a catch block");
            return nullptr;
        }
        stmt->catchBody = parseBlock();
        if (diags_.hasErrors()) return nullptr;
    }
    // `finally` is a keyword the lexer already produces, and leaving it here
    // meant the block after it was read as an expression statement — so a
    // `try/finally` was diagnosed as stray punctuation instead of as the
    // construct lowering names. A parser must consume all of what it claims.
    if (match(TokenKind::KwFinally)) {
        stmt->hasFinally = true;
        if (!check(TokenKind::LBrace)) {
            error("'{' to open a finally block");
            return nullptr;
        }
        stmt->finallyBody = parseBlock();
        if (diags_.hasErrors()) return nullptr;
    }
    if (!stmt->hasCatch && !stmt->hasFinally) {
        error("a 'try' requires a 'catch' or a 'finally'");
        return nullptr;
    }
    stmt->span.end = peek().span.begin;
    return stmt;
}

// `with (object) statement`. A keyword only here, at the head of a statement,
// so a name of that spelling is an ordinary one everywhere else. An early
// SyntaxError in strict code (ECMA-262 14.11.1).
StmtPtr Parser::parseWith() {
    if (strict_) {
        error("strict mode: the 'with' statement is not allowed (ECMA-262 14.11.1)");
        return nullptr;
    }
    const Span span = advance().span;
    if (!expect(TokenKind::LParen, "'(' after 'with'")) return nullptr;
    ExprPtr object = parseExpr();
    if (!object) return nullptr;
    if (!expect(TokenKind::RParen, "')' after the object of 'with'")) return nullptr;
    std::vector<StmtPtr> body = parseBlockOrSingleStmt();
    if (diags_.hasErrors()) return nullptr;
    const std::string ordinal = std::to_string(withOrdinal_++);
    return with_scope::makeStatement(std::move(object), std::move(body),
                                     fileId_ == 0 ? ordinal : std::to_string(fileId_) + "." + ordinal, span);
}

StmtPtr Parser::parseThrow() {
    const Token& kw = advance();
    auto stmt = std::make_unique<ThrowStmt>();
    stmt->span = kw.span;
    // The one restricted production with no fallback reading: `return` on its
    // own line is a statement that returns undefined, but `throw` has nothing
    // to throw, so the spec makes it a syntax error rather than inserting.
    if (atLineBreak()) {
        error("a line terminator is not allowed between 'throw' and its expression");
        return nullptr;
    }
    stmt->value = parseExpr();
    if (!stmt->value) return nullptr;
    consumeSemicolon("throw");
    stmt->span.end = stmt->value->span.end;
    return stmt;
}

}  // namespace bronze
