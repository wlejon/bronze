// `import` and `export` (ECMA-262 16.2.2 and 16.2.3). Both productions are
// module-level only and both reduce to a list of (local name, other name) pairs
// plus, sometimes, a specifier — which is all `src/modules` needs to build the
// graph and resolve the bindings.
//
// The declaration an `export` fronts is left in the statement list as an
// ordinary declaration, with the export recorded beside it. Nothing after the
// parser then has to know that a `class` or a `let` can be wrapped.

#include "parse/parser.h"
#include "ast/ast.h"

namespace bronze {

using namespace ast;

namespace {
// `from` and `as` are not reserved words — they are ordinary identifiers
// everywhere except in these two productions, which is why they are matched
// on text rather than on a token kind.
bool isContextual(const Token& t, std::string_view word) {
    return t.isWord(word);
}
}  // namespace

const Token* Parser::expectModuleExportName(const char* what, std::string& out) {
    if (!check(TokenKind::StringLiteral)) {
        const Token* name = expectPropertyName(what);
        if (name) out = std::string(name->text);
        return name;
    }
    const Token& tok = advance();
    out = decodeStringLiteral(tok.text.substr(1, tok.text.size() - 2), tok.span);
    // A surrogate alone is the three bytes ED A0..BF xx (WTF-8).
    for (size_t i = 0; i + 1 < out.size(); ++i) {
        if (static_cast<unsigned char>(out[i]) == 0xED && static_cast<unsigned char>(out[i + 1]) >= 0xA0) {
            diags_.error(tok.span, "an export name may not hold a lone surrogate (ECMA-262 16.2)");
            return nullptr;
        }
    }
    return diags_.hasErrors() ? nullptr : &tok;
}

bool Parser::checkImportBindings(const ImportDecl& decl) {
    for (const ImportSpecifier& spec : decl.specifiers) {
        if (!checkBindingName(spec.local, spec.span, "import")) return false;
    }
    return true;
}

void Parser::declaredNamesOf(const Stmt& stmt, std::vector<std::string>& out) {
    if (const auto* v = ast::exactAs<const VarDecl*>(&stmt)) {
        if (v->pattern) {
            for (auto& n : patternBoundNames(*v->pattern)) out.push_back(std::move(n));
        } else {
            out.push_back(v->name);
        }
    } else if (const auto* f = ast::exactAs<const FunctionDecl*>(&stmt)) {
        out.push_back(f->name);
    } else if (const auto* c = ast::exactAs<const ClassDecl*>(&stmt)) {
        out.push_back(c->name);
    }
}

// ECMA-262 16.2.2 WithClause, and its older spelling `assert`. `type` is the
// one attribute any host defines, so any other is refused by name.
bool Parser::parseImportAttributes(std::string* attributeType) {
    const bool isWith = isContextual(peek(), "with");
    if (!isWith && !(isContextual(peek(), "assert") && !peek().newlineBefore)) return true;
    if (peek(1).kind != TokenKind::LBrace) return true;
    advance();
    advance();  // '{'
    bool hasType = false;
    while (!check(TokenKind::RBrace)) {
        const Token& key = peek();
        std::string name;
        if (check(TokenKind::StringLiteral)) {
            advance();
            name = decodeStringLiteral(key.text.substr(1, key.text.size() - 2), key.span);
        } else {
            if (!expectPropertyName("an import attribute's name")) return false;
            name = std::string(key.text);
        }
        if (name == "type" && hasType) {
            diags_.error(key.span, "the import attribute 'type' is written twice (ECMA-262 16.2.2.1)");
            return false;
        }
        hasType = true;
        if (name != "type") {
            diags_.error(key.span, "unknown import attribute '" + name + "': only 'type' is defined");
            return false;
        }
        if (!expect(TokenKind::Colon, "':' after an import attribute's name")) return false;
        if (!check(TokenKind::StringLiteral)) {
            error("an import attribute's value must be a string");
            return false;
        }
        const Token& value = advance();
        if (attributeType) {
            *attributeType =
                decodeStringLiteral(value.text.substr(1, value.text.size() - 2), value.span);
        }
        if (!match(TokenKind::Comma)) break;
    }
    return expect(TokenKind::RBrace, "'}' to close import attributes") != nullptr;
}

ExprPtr Parser::parseImportCallTail(Span kw) {
    auto node = std::make_unique<DynamicImportExpr>();
    node->span = kw;
    node->specifier = parseAssign();
    if (!node->specifier) return nullptr;
    if (match(TokenKind::Comma) && !check(TokenKind::RParen)) {
        const Span at = peek().span;
        auto options = parseAssign();
        if (!options) return nullptr;
        // Which file an import() reads is decided when the program is built,
        // so what it is read as has to be written out.
        const auto valueOf = [](const Expr* e, std::string_view key) -> const Expr* {
            const auto* obj = ast::exactAs<const ObjectLit*>(e);
            if (!obj || obj->props.size() != 1 || obj->props[0].key != key) return nullptr;
            return obj->props[0].value.get();
        };
        const Expr* with = valueOf(options.get(), "with");
        const auto* type = ast::exactAs<const StringLit*>(valueOf(with, "type"));
        if (!type) {
            diags_.error(at, "unsupported construct: import() options other than a literal "
                             "'{ with: { type: \"...\" } }'");
            return nullptr;
        }
        node->attributeType = type->value;
        match(TokenKind::Comma);
    }
    if (!expect(TokenKind::RParen, "')' after dynamic import specifier")) return nullptr;
    return node;
}

bool Parser::parseFromClause(std::string& outSpecifier, Span& outSpan,
                             std::string* attributeType) {
    if (!isContextual(peek(), "from")) {
        error("expected 'from' after an import or export clause");
        return false;
    }
    advance();
    if (!check(TokenKind::StringLiteral)) {
        error("expected a module specifier string after 'from'");
        return false;
    }
    const Token& tok = advance();
    outSpan = tok.span;
    outSpecifier = decodeStringLiteral(tok.text.substr(1, tok.text.size() - 2), tok.span);
    return parseImportAttributes(attributeType);
}

// `= require("./y")` of TypeScript's `import x = require("./y")`. A file with
// no other kind of import or export never gets here: it is CommonJS, and the
// loader reads it so (modules/ts_commonjs.cpp).
bool Parser::parseImportEquals(ImportDecl& decl) {
    if (!typescript_) {
        error("'import x = require(...)' is TypeScript; a JavaScript file writes "
              "'import x from ...'");
        return false;
    }
    advance();  // '='
    if (!isContextual(peek(), "require") || peek(1).kind != TokenKind::LParen) {
        error("unsupported construct: 'import x = A.B' (TypeScript's import alias); write "
              "'const x = A.B', or 'type x = A.B' for a type");
        return false;
    }
    advance();  // 'require'
    advance();  // '('
    if (!check(TokenKind::StringLiteral)) {
        error("expected a module specifier string in 'import x = require(...)'");
        return false;
    }
    const Token& tok = advance();
    decl.isRequire = true;
    decl.specifierSpan = tok.span;
    decl.specifier = decodeStringLiteral(tok.text.substr(1, tok.text.size() - 2), tok.span);
    if (!expect(TokenKind::RParen, "')' after a module specifier")) return false;
    if (!consumeSemicolon("an import declaration")) return false;
    decl.span.end = peek().span.begin;
    return true;
}

bool Parser::parseImportDecl(std::vector<StmtPtr>& out) {
    const Token& kw = advance();  // 'import'

    if (check(TokenKind::LParen)) {
        advance();  // '('
        auto node = parseImportCallTail(kw.span);
        if (!node) return false;
        consumeSemicolon("a dynamic import expression");
        auto stmt = std::make_unique<ExprStmt>();
        stmt->span = node->span;
        stmt->expr = std::move(node);
        out.push_back(std::move(stmt));
        return true;
    }
    // `import.meta` is an EXPRESSION (13.3.12), not a ModuleItem, so the
    // statement router sends it to the expression production and never here.
    // The check stays because "never" is a property of that router rather than
    // of this function, and a router change that broke it would otherwise be
    // read as a malformed import declaration.
    if (check(TokenKind::Dot)) {
        error("internal error: import.meta reached the import-declaration parser");
        return false;
    }

    auto decl = std::make_unique<ImportDecl>();
    decl->span.begin = kw.span.begin;

    // `import "./x.js";` — no clause at all. The module is evaluated for its
    // side effects and binds nothing here.
    if (check(TokenKind::StringLiteral)) {
        const Token& tok = advance();
        decl->specifierSpan = tok.span;
        decl->specifier = decodeStringLiteral(tok.text.substr(1, tok.text.size() - 2), tok.span);
        if (!parseImportAttributes(&decl->attributeType)) return false;
        if (!consumeSemicolon("an import declaration")) return false;
        decl->span.end = peek().span.begin;
        out.push_back(std::move(decl));
        return true;
    }

    // TypeScript `import type ... from "..."`:
    // Distinguish `import type from "./x"` (default import named `type`) from
    // `import type Foo from "./x"`, `import type { A } from "./x"`, `import type * as ns from "./x"`.
    // Nothing of a type-only import exists at run time, so it leaves no
    // statement; the names it binds are recorded for the linker, which binds
    // them to the declarations the other module exports.
    if (typescript_ && isContextual(peek(), "type") && !peek(1).newlineBefore &&
        !isContextual(peek(1), "from") && peek(1).kind != TokenKind::Comma) {
        advance();  // 'type'
        std::vector<TypeImport> typeImports;
        if (check(TokenKind::Identifier) || check(TokenKind::KwOf)) {
            const Token& nameTok = advance();
            TypeImport imp;
            imp.imported = "default";
            imp.local = std::string(nameTok.text);
            imp.span = nameTok.span;
            if (check(TokenKind::Assign)) {
                if (!parseImportEquals(*decl)) return false;
                imp.specifier = decl->specifier;
                currentModule_->typeImports.push_back(std::move(imp));
                return true;
            }
            typeImports.push_back(std::move(imp));
        } else if (check(TokenKind::Star)) {
            advance();
            if (!isContextual(peek(), "as")) {
                error("expected 'as' after '*' in an import clause");
                return false;
            }
            advance();
            const Token* nameTok =
                expect(TokenKind::Identifier, "a namespace binding name after 'as'");
            if (!nameTok) return false;
            TypeImport imp;
            imp.isNamespace = true;
            imp.local = std::string(nameTok->text);
            imp.span = nameTok->span;
            typeImports.push_back(std::move(imp));
        } else if (check(TokenKind::LBrace)) {
            advance();
            while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) &&
                   !diags_.hasErrors()) {
                const Token* importedTok = expectPropertyName("an imported name");
                if (!importedTok) return false;
                TypeImport imp;
                imp.imported = std::string(importedTok->text);
                imp.local = imp.imported;
                imp.span = importedTok->span;
                if (isContextual(peek(), "as")) {
                    advance();
                    const Token* localTok =
                        expect(TokenKind::Identifier, "a binding name after 'as'");
                    if (!localTok) return false;
                    imp.local = std::string(localTok->text);
                }
                typeImports.push_back(std::move(imp));
                if (!match(TokenKind::Comma)) break;
            }
            if (!expect(TokenKind::RBrace, "'}' to close an import clause")) return false;
        } else {
            error("expected a binding, '{' or '*' after 'import type'");
            return false;
        }
        std::string specifier;
        Span specifierSpan;
        if (!parseFromClause(specifier, specifierSpan)) return false;
        if (!consumeSemicolon("an import declaration")) return false;
        for (auto& imp : typeImports) {
            imp.specifier = specifier;
            currentModule_->typeImports.push_back(std::move(imp));
        }
        return true;
    }

    bool expectFrom = false;
    bool skippedInlineTypeSpec = false;
    // `import { type T, v }`: the `type` specifiers bind no value and leave
    // the declaration; they are recorded as type imports instead.
    std::vector<TypeImport> inlineTypeImports;

    // ImportedDefaultBinding, which may be followed by `, { ... }` or
    // `, * as ns`.
    if (check(TokenKind::Identifier) || check(TokenKind::KwOf)) {
        const Token& nameTok = advance();
        if (check(TokenKind::Assign)) {
            ImportSpecifier spec;
            spec.imported = "module.exports";
            spec.local = std::string(nameTok.text);
            spec.span = nameTok.span;
            if (!parseImportEquals(*decl)) return false;
            decl->specifiers.push_back(std::move(spec));
            out.push_back(std::move(decl));
            return true;
        }
        ImportSpecifier spec;
        spec.isDefault = true;
        spec.imported = "default";
        spec.local = std::string(nameTok.text);
        spec.span = nameTok.span;
        decl->specifiers.push_back(std::move(spec));
        expectFrom = true;
        if (match(TokenKind::Comma)) expectFrom = false;
    }

    if (check(TokenKind::Star)) {
        const Token& star = advance();
        if (!isContextual(peek(), "as")) {
            error("expected 'as' after '*' in an import clause");
            return false;
        }
        advance();
        const Token* nameTok = expect(TokenKind::Identifier, "a namespace binding name after 'as'");
        if (!nameTok) return false;
        ImportSpecifier spec;
        spec.isNamespace = true;
        spec.local = std::string(nameTok->text);
        spec.span = star.span;
        decl->specifiers.push_back(std::move(spec));
    } else if (check(TokenKind::LBrace)) {
        advance();
        while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
            // Check for inline `type` modifier: `import { type Foo, type Bar as Baz, val }`
            const bool isInlineType =
                typescript_ && isContextual(peek(), "type") && !peek(1).newlineBefore &&
                isIdentifierName(peek(1).kind) &&
                !(isContextual(peek(1), "as") && !isContextual(peek(2), "as"));
            if (isInlineType) {
                advance();  // 'type'
                skippedInlineTypeSpec = true;
            }
            // The imported name is an IdentifierName — `import { default as d }`
            // and `import { delete as del }` are both legal — while the local
            // binding is an Identifier, because it is a binding.
            ImportSpecifier spec;
            const Token* importedTok = expectModuleExportName("an imported name", spec.imported);
            if (!importedTok) return false;
            spec.local = spec.imported;
            spec.span = importedTok->span;
            if (isContextual(peek(), "as")) {
                advance();
                const Token* localTok = expect(TokenKind::Identifier, "a binding name after 'as'");
                if (!localTok) return false;
                spec.local = std::string(localTok->text);
            } else if (importedTok->kind != TokenKind::Identifier && importedTok->kind != TokenKind::KwOf) {
                // `import { default }` binds a name that cannot be written.
                error("a reserved word imported by name needs 'as': write "
                      "'import { default as d }'");
                return false;
            }
            if (isInlineType) {
                TypeImport imp;
                imp.imported = spec.imported;
                imp.local = spec.local;
                imp.span = spec.span;
                inlineTypeImports.push_back(std::move(imp));
            } else {
                decl->specifiers.push_back(std::move(spec));
            }
            if (!match(TokenKind::Comma)) break;
        }
        if (!expect(TokenKind::RBrace, "'}' to close an import clause")) return false;
    } else if (!expectFrom) {
        error("expected a binding, '{', '*' or a module specifier after 'import'");
        return false;
    }

    if (!checkImportBindings(*decl)) return false;
    if (!parseFromClause(decl->specifier, decl->specifierSpan, &decl->attributeType)) return false;
    if (!consumeSemicolon("an import declaration")) return false;
    for (auto& imp : inlineTypeImports) {
        imp.specifier = decl->specifier;
        currentModule_->typeImports.push_back(std::move(imp));
    }
    decl->span.end = peek().span.begin;
    if (skippedInlineTypeSpec && decl->specifiers.empty()) {
        return true;
    }
    out.push_back(std::move(decl));
    return true;
}

bool Parser::parseExportDecl(std::vector<StmtPtr>& out) {
    const Token& kw = advance();  // 'export'
    auto names = std::make_unique<ExportNamesDecl>();
    names->span.begin = kw.span.begin;

    if (check(TokenKind::Assign)) {
        if (!typescript_) {
            error("'export =' is TypeScript; a JavaScript file writes 'export default'");
            return false;
        }
        // In a file with ES imports as well (parseImportEquals says where the
        // others go): the value is what an import of the default and what a
        // require() of the file get.
        advance();
        auto expr = parseAssign();
        if (!expr) return false;
        auto value = std::make_unique<VarDecl>();
        value->span = expr->span;
        value->isConst = true;
        value->name = "default";
        value->init = std::move(expr);
        for (const char* exported : {"default", "module.exports"}) {
            ExportSpecifier spec;
            spec.local = "default";
            spec.exported = exported;
            spec.span = value->span;
            names->specifiers.push_back(std::move(spec));
        }
        out.push_back(std::move(value));
        if (!consumeSemicolon("an export assignment")) return false;
        names->span.end = peek().span.begin;
        out.push_back(std::move(names));
        return true;
    }

    // TypeScript `export import x = require("./y")`: the import, and its
    // binding exported under its own name.
    if (typescript_ && check(TokenKind::KwImport)) {
        const size_t name = isContextual(peek(1), "type") && peek(2).kind != TokenKind::Assign ? 2 : 1;
        if ((peek(name).kind == TokenKind::Identifier || peek(name).kind == TokenKind::KwOf) &&
            peek(name + 1).kind == TokenKind::Assign) {
            const std::string bound(peek(name).text);
            const Span boundSpan = peek(name).span;
            if (!parseImportDecl(out)) return false;
            if (name == 2) {
                TypeExport exp;
                exp.local = bound;
                exp.exported = bound;
                exp.span = boundSpan;
                currentModule_->typeExports.push_back(std::move(exp));
                return true;
            }
            ExportSpecifier spec;
            spec.local = bound;
            spec.exported = bound;
            spec.span = boundSpan;
            names->specifiers.push_back(std::move(spec));
            names->span.end = peek().span.begin;
            out.push_back(std::move(names));
            return true;
        }
    }

    // TypeScript `export type * from './x'` or `export type { ... } [from './x']`
    if (typescript_ && isContextual(peek(), "type") && !peek(1).newlineBefore &&
        (peek(1).kind == TokenKind::Star || peek(1).kind == TokenKind::LBrace)) {
        advance();  // 'type'
        if (match(TokenKind::Star)) {
            TypeExport exp;
            exp.isStar = true;
            exp.hasFrom = true;
            exp.span = kw.span;
            if (isContextual(peek(), "as")) {
                advance();
                const Token* aliasTok = expectPropertyName("an export name after 'as'");
                if (!aliasTok) return false;
                exp.exported = std::string(aliasTok->text);
            }
            Span fromSpan;
            if (!parseFromClause(exp.fromSpecifier, fromSpan)) return false;
            currentModule_->typeExports.push_back(std::move(exp));
            return consumeSemicolon("an export type declaration");
        }
        advance();  // '{'
        std::vector<TypeExport> typeExports;
        while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
            const Token* localTok = expectPropertyName("an exported type name");
            if (!localTok) return false;
            TypeExport exp;
            exp.local = std::string(localTok->text);
            exp.exported = exp.local;
            exp.span = localTok->span;
            if (isContextual(peek(), "as")) {
                advance();
                const Token* asTok = expectPropertyName("an export name after 'as'");
                if (!asTok) return false;
                exp.exported = std::string(asTok->text);
            }
            typeExports.push_back(std::move(exp));
            if (!match(TokenKind::Comma)) break;
        }
        if (!expect(TokenKind::RBrace, "'}' to close an export type clause")) return false;
        std::string fromSpecifier;
        const bool hasFrom = isContextual(peek(), "from");
        if (hasFrom) {
            Span fromSpan;
            if (!parseFromClause(fromSpecifier, fromSpan)) return false;
        }
        for (auto& exp : typeExports) {
            exp.hasFrom = hasFrom;
            exp.fromSpecifier = fromSpecifier;
            currentModule_->typeExports.push_back(std::move(exp));
        }
        return consumeSemicolon("an export type declaration");
    }

    // TypeScript `export type Name = ...`, `export interface Name ...`,
    // `export declare ...`: a type declaration, exported under its own name.
    auto exportType = [&](const std::string& name, const std::string& exported) {
        if (name.empty()) return;
        TypeExport exp;
        exp.local = name;
        exp.exported = exported.empty() ? name : exported;
        exp.span = kw.span;
        currentModule_->typeExports.push_back(std::move(exp));
    };
    if (isTypeAliasDeclStart() || isInterfaceDeclStart() || isDeclareStmtStart()) {
        std::string declared;
        const bool ok = isTypeAliasDeclStart()   ? parseTypeAliasDecl(&declared)
                        : isInterfaceDeclStart() ? parseInterfaceDecl(&declared)
                                                 : parseDeclareStmt(&declared);
        if (ok) exportType(declared, "");
        return ok;
    }

    // `export * from './x'` and `export * as ns from './x'`. Which names the
    // first form contributes is a question about the OTHER module, so the
    // parser records the star and the linker expands it.
    if (check(TokenKind::Star)) {
        advance();
        names->isStar = true;
        if (isContextual(peek(), "as")) {
            advance();
            if (!expectModuleExportName("an export name after 'as'", names->starAlias)) return false;
        }
        if (!parseFromClause(names->fromSpecifier, names->fromSpan, &names->attributeType)) {
            return false;
        }
        names->hasFrom = true;
        if (!consumeSemicolon("an export declaration")) return false;
        names->span.end = peek().span.begin;
        out.push_back(std::move(names));
        return true;
    }

    // `export { a, b as c }` and `export { a } from './x'`.
    if (check(TokenKind::LBrace)) {
        advance();
        bool skippedInlineType = false;
        const Token* stringLocal = nullptr;
        std::vector<TypeExport> inlineTypeExports;
        while (!check(TokenKind::RBrace) && !check(TokenKind::EndOfFile) && !diags_.hasErrors()) {
            const bool isInlineType =
                typescript_ && isContextual(peek(), "type") && !peek(1).newlineBefore &&
                isIdentifierName(peek(1).kind) &&
                !(isContextual(peek(1), "as") && !isContextual(peek(2), "as"));
            if (isInlineType) {
                advance();  // 'type'
                skippedInlineType = true;
            }
            ExportSpecifier spec;
            const Token* localTok = expectModuleExportName("an exported name", spec.local);
            if (!localTok) return false;
            if (localTok->kind == TokenKind::StringLiteral && stringLocal == nullptr) stringLocal = localTok;
            spec.exported = spec.local;
            spec.span = localTok->span;
            if (isContextual(peek(), "as")) {
                advance();
                if (!expectModuleExportName("an export name after 'as'", spec.exported)) return false;
            }
            if (isInlineType) {
                TypeExport exp;
                exp.local = spec.local;
                exp.exported = spec.exported;
                exp.span = spec.span;
                inlineTypeExports.push_back(std::move(exp));
            } else {
                names->specifiers.push_back(std::move(spec));
            }
            if (!match(TokenKind::Comma)) break;
        }
        if (!expect(TokenKind::RBrace, "'}' to close an export clause")) return false;
        if (isContextual(peek(), "from")) {
            if (!parseFromClause(names->fromSpecifier, names->fromSpan, &names->attributeType)) {
                return false;
            }
            names->hasFrom = true;
        } else if (stringLocal != nullptr) {
            diags_.error(stringLocal->span, "a string names an export of another module: it needs a 'from'");
            return false;
        }
        for (auto& exp : inlineTypeExports) {
            exp.hasFrom = names->hasFrom;
            exp.fromSpecifier = names->fromSpecifier;
            currentModule_->typeExports.push_back(std::move(exp));
        }
        if (!consumeSemicolon("an export declaration")) return false;
        names->span.end = peek().span.begin;
        if (skippedInlineType && names->specifiers.empty()) {
            return true;
        }
        out.push_back(std::move(names));
        return true;
    }

    // `export default ...`. The three right-hand sides are a hoisted function
    // declaration, a class declaration, and an AssignmentExpression — and the
    // first two may be anonymous, which is the one place in the grammar a
    // declaration has no name. They get one anyway ("default", a reserved
    // word, so it can never collide with something the source wrote) because
    // everything downstream identifies a function by its name.
    if (check(TokenKind::KwDefault)) {
        const Token& defTok = advance();
        if (typescript_ && check(TokenKind::Identifier) && peek().text == "interface" &&
            !peek(1).newlineBefore) {
            std::string declared;
            if (!parseInterfaceDecl(&declared)) return false;
            exportType(declared, "default");
            return true;
        }
        ExportSpecifier spec;
        spec.exported = "default";
        spec.span = defTok.span;

        if (check(TokenKind::KwFunction)) {
            lastFunctionWasOverload_ = false;
            auto fn = parseFunctionDecl(/*isExported=*/true, "default");
            if (!fn) return lastFunctionWasOverload_;
            spec.local = static_cast<const FunctionDecl*>(fn.get())->name;
            out.push_back(std::move(fn));
        } else if (asyncModifiesFunction()) {
            // `export default async function () {}` — 16.2.3.7 admits the
            // async hoistable form exactly where it admits the plain one.
            lastFunctionWasOverload_ = false;
            auto fn = parseAsyncFunctionDecl(/*isExported=*/true, "default");
            if (!fn) return lastFunctionWasOverload_;
            spec.local = static_cast<const FunctionDecl*>(fn.get())->name;
            out.push_back(std::move(fn));
        } else if (check(TokenKind::KwClass) || check(TokenKind::At) ||
                   isAbstractClassDeclStart()) {
            if (check(TokenKind::At) && !parseClassDecorators(/*allowExport=*/false)) return false;
            if (isAbstractClassDeclStart()) advance();  // 'abstract'
            auto cls = parseClass("default");
            if (!cls) return false;
            std::vector<std::string> declared;
            declaredNamesOf(*cls, declared);
            spec.local = declared.at(0);
            out.push_back(std::move(cls));
        } else {
            // `export default <expr>;` binds an anonymous constant that only
            // an importer can name. A `const` and not a `let`: 16.2.3.7 makes
            // it immutable, and nothing in this file can refer to it at all.
            auto expr = parseAssign();
            if (!expr) return false;
            auto decl = std::make_unique<VarDecl>();
            decl->span = expr->span;
            decl->isConst = true;
            decl->name = "default";
            decl->init = std::move(expr);
            spec.local = "default";
            out.push_back(std::move(decl));
            if (!consumeSemicolon("an export default declaration")) return false;
        }
        names->specifiers.push_back(std::move(spec));
        names->span.end = peek().span.begin;
        out.push_back(std::move(names));
        return true;
    }

    // `export <declaration>` — the declaration is an ordinary statement and
    // is parsed by the ordinary production. Every name it binds is exported
    // under its own spelling, patterns included: `export const { a, b } = o`
    // exports two.
    const size_t firstDecl = out.size();
    if (check(TokenKind::KwFunction)) {
        lastFunctionWasOverload_ = false;
        auto fn = parseFunctionDecl(/*isExported=*/true);
        if (!fn) return lastFunctionWasOverload_;
        out.push_back(std::move(fn));
    } else if (asyncModifiesFunction()) {
        lastFunctionWasOverload_ = false;
        auto fn = parseAsyncFunctionDecl(/*isExported=*/true);
        if (!fn) return lastFunctionWasOverload_;
        out.push_back(std::move(fn));
    } else if (check(TokenKind::KwClass) || check(TokenKind::At) || isAbstractClassDeclStart()) {
        if (check(TokenKind::At) && !parseClassDecorators(/*allowExport=*/false)) return false;
        if (isAbstractClassDeclStart()) advance();  // 'abstract'
        auto cls = parseClass();
        if (!cls) return false;
        out.push_back(std::move(cls));
    } else if (isEnumDeclStart()) {
        if (!parseEnumDecl(out)) return false;
    } else if (isNamespaceDeclStart()) {
        // A namespace with runtime members is exported as a value below, and
        // its type follows the value (the linker exports the type of every
        // name exported that has one). One holding only types emits nothing,
        // so its name is exported as a type here.
        const std::string nsName =
            isIdentifierName(peek(1).kind) ? std::string(peek(1).text) : std::string();
        if (!parseNamespaceDecl(out)) return false;
        if (out.size() == firstDecl) {
            exportType(nsName, "");
            return true;
        }
    } else if (check(TokenKind::KwConst) || check(TokenKind::KwLet) || check(TokenKind::KwVar)) {
        if (!parseVarDecl(out)) return false;
    } else {
        error("expected a declaration, '{', '*' or 'default' after 'export'");
        return false;
    }

    std::vector<std::string> declared;
    for (size_t i = firstDecl; i < out.size(); ++i) declaredNamesOf(*out[i], declared);
    for (const auto& name : declared) {
        ExportSpecifier spec;
        spec.local = name;
        spec.exported = name;
        spec.span = out[firstDecl]->span;
        names->specifiers.push_back(std::move(spec));
    }
    names->span.end = peek().span.begin;
    out.push_back(std::move(names));
    return true;
}

}  // namespace bronze
