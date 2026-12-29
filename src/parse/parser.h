#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ast/ast.h"
#include "ast/clone.h"
#include "lex/token.h"
#include "parse/eval_code.h"
#include "parse/source_options.h"
#include "support/diagnostics.h"
#include "support/source.h"

namespace bronze {

// Recursive-descent parser over the token stream. One method per grammar
// production; expression parsing is precedence-climbing. Errors are
// diagnosed and abort the current production — there is no error recovery
// yet (a parse with errors returns nullptr and the caller must check the
// sink; partial ASTs are never returned).
class Parser {
public:
    // `fileId` is the module graph's numbering of this file. It is used for one
    // thing: qualifying the IL symbol the parser invents for an object-literal
    // method, whose ordinal is per parser and therefore per file, so two files
    // each holding `{ next() {} }` would otherwise agree on `obj.0.next`. File
    // 0 — a single-file build's only file, and a graph's entry — is spelled
    // exactly as it was before modules existed.
    Parser(std::vector<Token> tokens, DiagnosticSink& diags, uint16_t fileId = 0)
        : tokens_(std::move(tokens)), diags_(diags), fileId_(fileId) {}

    // Parses a whole module (a file). Consumes ALL input: trailing tokens
    // after the last declaration are a hard error. Two outcomes and no third
    // — a module that consumed every token, or a diagnostic — because a
    // parser that returns what it managed and stays quiet loses the rest of
    // the file silently. Pinned by "a module is never returned with input
    // left unconsumed" in tests/parse.
    //
    // `forceStrict` is ECMA-262 11.2.2, "module code is always strict mode
    // code". The parser cannot decide that for itself — what makes a file
    // module code is how it was REACHED, and the first `import` is a statement
    // in, far too late for the early errors that depend on the mode — so the
    // module loader decides and says so here. A `"use strict"` prologue still
    // selects strict on its own; this only takes away the option of sloppy.
    //
    // Whether the file is TypeScript is decided from `name` as well (see
    // isTypeScriptPath): the module graph names every file by its path, and
    // the extension is the only thing that says which grammar the author
    // wrote in.
    std::unique_ptr<ast::Module> parseModule(std::string name, bool forceStrict = false);

    // `.ts`, `.tsx`, `.mts` and `.cts` — the extensions TypeScript itself reads as
    // TypeScript source. Everything else, `.js` included, is JavaScript.
    static bool isTypeScriptPath(std::string_view path);

    // Reads the file as TypeScript whatever parseModule's name says, for a
    // caller whose module name is not the file's path.
    Parser& setTypeScript(bool on) {
        typescript_ = on;
        return *this;
    }

    // Parses the file as a joined unit of classic scripts, each after a
    // top-level `globalThis.<marker> = <n>;`: each script's Directive
    // Prologue decides its own strictness (ast::Module::scriptStrictness).
    Parser& setClassicScriptMarker(std::string marker) {
        classicScriptMarker_ = std::move(marker);
        return *this;
    }

    // The file is parsed strict, as module code is, and yet declares nothing a
    // module does: the early errors of module code alone are not its own.
    Parser& setScriptGoal(bool on) {
        scriptGoal_ = on;
        return *this;
    }

    // The file is a classic script, or a joined unit of them
    // (ast::Module::classicScript).
    Parser& setClassicScript(bool on) {
        classicScript_ = on;
        return *this;
    }

    // The file is the text of an `eval` (ast::Module::evalCode).
    Parser& setEvalCode(std::optional<std::string> scope) {
        evalCode_ = std::move(scope);
        if (evalCode_) evalCaller_ = with_scope::readCaller(*evalCode_);
        return *this;
    }

    // How the file is read where its text does not say (source_options.h).
    // `buffer` is the file itself, for the positions jsxDEV is handed.
    Parser& setSourceOptions(SourceOptions options, const SourceBuffer* buffer) {
        options_ = std::move(options);
        sourceBuffer_ = buffer;
        return *this;
    }

    // Leaves the names that are looked for at run time as written, for a caller
    // that changes the tree before with_scope::resolveNames
    // (ast::Module::hasOpenNames).
    Parser& setKeepsOpenNames(bool on) {
        keepsOpenNames_ = on;
        return *this;
    }

    // Leaves out what the parser rewrites for lowering's sake alone
    // (mapped_arguments.h, rebindable.h), for a reader of the program as it is
    // written.
    Parser& setKeepsAsWritten(bool on) {
        keepsAsWritten_ = on;
        return *this;
    }

private:
    std::vector<Token> tokens_;
    DiagnosticSink& diags_;
    uint16_t fileId_ = 0;
    size_t pos_ = 0;
    static constexpr uint32_t kMaxNestingDepth = 1024;
    uint32_t nestingDepth_ = 0;

    struct DepthGuard {
        Parser& p;
        bool ok;
        explicit DepthGuard(Parser& parser)
            : p(parser), ok(parser.nestingDepth_ < kMaxNestingDepth) {
            if (ok) {
                ++p.nestingDepth_;
            } else if (!p.diags_.hasErrors()) {
                p.error("maximum nesting depth exceeded");
            }
        }
        ~DepthGuard() {
            if (ok) --p.nestingDepth_;
        }
        explicit operator bool() const noexcept { return ok; }
    };

    // The height of a chain. `a + b + c`, `a.b.c()` and `a, b, c` are parsed in
    // a loop and nest no parser call, but the tree they make leans as deep as
    // the chain is long, and everything after the parser walks it by recursion:
    // an 8 MB stack holds about 1,700 links of `||`, the costliest.
    static constexpr uint32_t kMaxTreeHeight = 1500;
    // The height of the expression parsed last, and the tallest of the
    // AssignmentExpressions finished inside what is being parsed now.
    uint32_t exprHeight_ = 0;
    uint32_t innerHeight_ = 0;

    // One more link over a chain whose other operand is `other` high.
    bool growChain(uint32_t other) {
        exprHeight_ = (exprHeight_ > other ? exprHeight_ : other) + 1;
        if (exprHeight_ <= kMaxTreeHeight) return true;
        if (!diags_.hasErrors()) error("an expression chains more than 1500 operators");
        return false;
    }

    void noteInnerHeight() {
        if (exprHeight_ > innerHeight_) innerHeight_ = exprHeight_;
    }

    // Measures what is parsed inside one operand or link apart from its
    // siblings, and gives the enclosing construct its own measure back.
    struct InnerHeight {
        Parser& p;
        uint32_t outer;
        explicit InnerHeight(Parser& parser) : p(parser), outer(parser.innerHeight_) {
            p.innerHeight_ = 0;
        }
        ~InnerHeight() { p.innerHeight_ = outer; }
        InnerHeight(const InnerHeight&) = delete;
        InnerHeight& operator=(const InnerHeight&) = delete;
    };
    // Which class a `super` in the body being parsed belongs to, and whether
    // there is one at all. A class body or an object literal method is where
    // `super` is legal.
    enum class SuperBindingKind {
        None,
        Class,
        ObjectLiteral,
    };
    SuperBindingKind superBindingKind_ = SuperBindingKind::None;
    std::string currentClassSuper_;
    // The home-binding suffix of the class whose body is being parsed (ast.h
    // ClassDecl::homeSuffix), and whether a `super.x` in it has used it.
    std::string currentClassHome_;
    bool currentClassHomeUsed_ = false;
    const ast::Expr* currentClassSuperExpr_ = nullptr;
    bool inClassMethod_ = false;
    // For object literal methods: the name of the synthetic closure slot
    // holding the home object, and pointer to the outer literal's usage flag.
    std::string currentHomeObjectName_;
    bool* currentHomeObjectUsedSuper_ = nullptr;
    size_t objectHomeOrdinal_ = 0;
    // Whether the class element being parsed is `static`, which decides where
    // a `super.x` inside it starts its lookup (ast::SuperMember::fromStatic).
    bool inStaticElement_ = false;
    // Whether the operand `parseUnaryPrefix` just produced is an
    // unparenthesized unary expression, which is the one thing `**` may not
    // have on its left (ECMA-262 13.6: the left operand is an
    // UpdateExpression, so `++a ** 2` is fine and `-a ** 2` is not). Set at
    // every return of that function, read only by the `**` rung of
    // `parseBinary`.
    bool lastOperandIsUnary_ = false;
    // Ordinal of the next object-literal method, used only to build an IL
    // function name for it. Lowering keys `functionIndices_` on that name, so
    // a method called `next` must NOT be named `next` — a method name is a
    // property key and never a binding — and two literals in one module must
    // not agree on a name either, or the second's body would silently replace
    // the first's.
    size_t objectMethodOrdinal_ = 0;
    // Whether the statement about to be parsed is directly in the module's
    // body. `import` and `export` are legal there and nowhere else (ECMA-262
    // 16.2), and the parser is the only place that still knows the
    // difference — by the time the linker sees a statement list it cannot
    // tell a module body from a block.
    bool atModuleTopLevel_ = false;
    // Generator state. `yield` is not a reserved word — it is contextual, and
    // only inside a generator BODY — so this one flag decides whether the
    // identifier spelled `yield` is an operator here or an ordinary name.
    bool inGeneratorBody_ = false;
    // Ordinal of the next for-in/of head that assigns a property reference,
    // for the per-iteration temporary its desugaring declares
    // (parseForAssignmentHead). File-qualified: two files' first such heads
    // must not name one temporary.
    size_t forHeadOrdinal_ = 0;
    // `with` statements parsed so far, which numbers the constants that hold
    // their objects (with_scope.h).
    size_t withOrdinal_ = 0;
    bool callsEval_ = false;  // by its name
    bool keepsOpenNames_ = false;
    bool keepsAsWritten_ = false;
    bool classicScript_ = false;
    bool scriptGoal_ = false;
    std::optional<std::string> evalCode_;
    with_scope::Caller evalCaller_;
    // For a call of `eval` by its name under the cursor.
    std::shared_ptr<const ast::EvalSite> evalSite();
    // Async state, the shape of the generator flag above: `await` is not a
    // reserved word — it is contextual, and only inside an async function
    // BODY — so this one flag decides whether the identifier spelled `await`
    // is an operator here or an ordinary name.
    bool inAsyncBody_ = false;
    size_t functionDepth_ = 0;
    // What the code under the cursor may not spell as a name, and whether it
    // may call the parent constructor (FunctionScope).
    struct NameRules {
        bool yieldReserved = false;
        bool awaitReserved = false;
        // A class static block's body bars `await`, arrows in it included, and
        // that body and a field's initializer bar `arguments` (15.7.1).
        bool inStaticBlock = false;
        bool argumentsBarred = false;
        bool superCallAllowed = false;
        bool returnBarred = false;  // a static block itself, not a function in it
        bool hasNewTarget = false;
        // The `super` of the caller of eval code, in no function of the text.
        bool callersSuper = false;
        bool callersSuperCall = false;
    };
    NameRules nameRules_;
    // Module code, where `await` is a reserved word throughout (12.7.2).
    bool moduleCode_ = false;
    // Whether the function body just read has a `"use strict"` of its own.
    bool bodySaysStrict_ = false;
    // Whether the code under the cursor is STRICT (ECMA-262 11.2.2).
    // Strictness is a property of a Script or a function body, decided by that
    // body's Directive Prologue and fixed for good at parse time — so a flag
    // that follows the cursor is the whole of it: everything written inside a
    // strict body is parsed with it set, which is exactly what "a function
    // declared inside strict code is strict" means. Nothing later can ask the
    // question, which is why the answer is written onto the AST nodes here.
    bool strict_ = false;
    std::string classicScriptMarker_;
    // Whether the file binds a name `undefined` anywhere (Parser::expect),
    // so parseModule runs ts_rewrite::bindUndefinedReferences on it.
    bool bindsUndefined_ = false;
    // Whether this file is TypeScript (parseModule decides, from its name).
    // Several TypeScript productions are spelled with tokens that already mean
    // something in JavaScript — `a < b > (c)` is two comparisons in JavaScript
    // and a generic call in TypeScript, `type`, `namespace` and `declare` are
    // ordinary identifiers — so a `.js` file must never see them. What stays
    // on in both grammars is the annotation syntax bronze read in `.js` before
    // it read TypeScript (`let x: T`, `(a: T): R => …`), because no JavaScript
    // program spells a colon there.
    bool typescript_ = false;
    // Whether the statement about to be parsed sits directly in a namespace
    // body, the one place other than the module's top level TypeScript lets a
    // namespace be declared. Cleared by parseStatement the way
    // atModuleTopLevel_ is, so a nested block sees false.
    bool atNamespaceTopLevel_ = false;
    // Where the statement about to be parsed stands: in a statement list, as
    // the branch of an `if`, after a label in a list, or as another
    // statement's whole body. Cleared as atNamespaceTopLevel_ is.
    enum class StatementPosition : uint8_t { List, IfBranch, Labelled, Body };
    StatementPosition statementPosition_ = StatementPosition::List;
    bool checkSingleStatement(StatementPosition position);
    // Whether a `let` under the cursor is a name here, which sloppy code
    // allows (14.3.1, 13.1): one that starts no declaration.
    bool letIsName(StatementPosition position) const;
    bool inSwitchClause_ = false;
    ast::Module* currentModule_ = nullptr;
    bool inConditionalThen_ = false;
    bool lastFunctionWasOverload_ = false;
    size_t speculativeDepth_ = 0;
    // True while reading the extends type of a conditional type, where
    // TypeScript allows no conditional type unbracketed and so reads `infer U
    // extends C` as a constraint whatever follows. Any type read through
    // parseTypeAnnotation (a bracketed one) clears it.
    bool inConditionalExtends_ = false;
    std::vector<std::pair<size_t, Token>> tokenEditsLog_;
    // A type declaration made while speculating, with what the scope held
    // under that name before it, so that a rolled-back lookahead leaves the
    // scope as it found it (see declareType).
    struct TypeDeclUndo {
        ast::TypeScope* scope;
        std::string name;
        ast::TypeDeclPtr previous;
    };
    std::vector<TypeDeclUndo> typeDeclUndo_;
    // The type scopes enclosing the cursor, innermost last. Empty when there
    // is no module to own them, in which case references carry no scope and
    // name nothing.
    std::vector<ast::TypeScope*> typeScopes_;
    // Everything a speculative parse may change, so that one call puts it
    // back: the cursor, the split `>>` tokens, the diagnostics, and the type
    // declarations made since.
    struct SpeculationMark {
        size_t pos;
        size_t edits;
        size_t diags;
        size_t typeDecls;
    };
    SpeculationMark markSpeculation() const;
    void rollbackSpeculation(const SpeculationMark& mark);

    const Token& peek(size_t ahead = 0) const;
    const Token& advance();
    // The token the cursor just moved PAST. A node's `span.end` used to be
    // `peek().span.begin` — the start of the next token — which swept the
    // whitespace and any comment between the two into the node. That is
    // invisible in a diagnostic, which only ever renders the start, but
    // `Function.prototype.toString` returns the span's bytes verbatim, and
    // the trailing `/* ... */` came back with them.
    const Token& previous() const { return tokens_[pos_ > 0 ? pos_ - 1 : 0]; }
    bool check(TokenKind kind) const { return peek().kind == kind; }
    bool match(TokenKind kind);
    const Token* expect(TokenKind kind, const char* what);
    // An IdentifierName (ECMA-262 12.7.1), which is an identifier OR a
    // reserved word. `o.delete`, `o.new` and `{ default: 1 }` are all legal
    // JavaScript and all of them reached bronze's lexer as keyword tokens, so
    // an `expect(Identifier, ...)` after a `.` rejected the ordinary spelling
    // of `Map.prototype.delete`. Only the position decides: a reserved word
    // is a name only after `.`, `?.` or in a property-key slot.
    const Token* expectPropertyName(const char* what);
    // A ModuleExportName: an IdentifierName, or a string with no lone
    // surrogate in it. `out` is the name it denotes.
    const Token* expectModuleExportName(const char* what, std::string& out);
    // Every name an import declaration binds is a BindingIdentifier.
    bool checkImportBindings(const ast::ImportDecl& decl);
    static bool isIdentifierName(TokenKind kind);
    static bool isIdentifier(TokenKind kind) {
        return kind == TokenKind::Identifier || kind == TokenKind::KwOf;
    }
    void error(const char* message);
    // Consumes a statement's terminating semicolon, or inserts one where
    // ECMA-262 12.10 says the program means one. Every statement terminator
    // goes through here; the semicolons that are punctuation of a production —
    // the two in a `for` header — go through expect() instead.
    bool consumeSemicolon(const char* what);
    // Whether a line terminator precedes the next token. The restricted
    // productions (`return`, `throw`, `break`, `continue`, postfix `++`/`--`)
    // are the only readers.
    bool atLineBreak() const { return peek().newlineBefore; }

    // Appends to a statement LIST rather than returning one node, because two
    // productions do not map to exactly one statement: `let a = 1, b = 2` is
    // several (each declarator is its own binding, and wrapping them in a
    // BlockStmt would give them a scope they do not have), and the empty
    // statement is none at all. Returns false on a diagnosed error.
    bool parseStatement(std::vector<ast::StmtPtr>& out);
    // `defaultName` is used only for `export default function () {}`, the
    // one production in which a DECLARATION may be anonymous. Everything
    // downstream identifies a function by its name, so it gets one.
    ast::StmtPtr parseFunctionDecl(bool isExported, const std::string& defaultName = "");
    // --- parser_module.cpp: `import` and `export` ------------- Both append
    // rather than return: `export const a = 1, b = 2` is two declarations plus
    // the record of what they export, and a side-effect `import` is one node
    // with no bindings at all.
    bool parseImportDecl(std::vector<ast::StmtPtr>& out);
    bool parseExportDecl(std::vector<ast::StmtPtr>& out);
    // The `from "spec"` tail and its attributes, with the cursor on `from`.
    // False on a diagnosed error.
    bool parseFromClause(std::string& outSpecifier, Span& outSpan,
                         std::string* attributeType = nullptr);
    bool parseImportEquals(ast::ImportDecl& decl);
    // `with { type: "json" }` after a specifier, or nothing.
    bool parseImportAttributes(std::string* attributeType);
    // `import(` has been read, `import` being at `kw`: the rest of the call.
    ast::ExprPtr parseImportCallTail(Span kw);
    // The names a statement declares, for `export <declaration>` — which
    // exports every name the declaration binds, patterns included.
    static void declaredNamesOf(const ast::Stmt& stmt, std::vector<std::string>& out);
    // One `VarDecl` per declarator of the BindingList (ECMA-262 14.3.1),
    // appended in source order. `isStatement` is false inside a `for` header,
    // where the declaration is followed by the header's own semicolon and ASI
    // must not apply.
    bool parseVarDecl(std::vector<ast::StmtPtr>& out, bool isStatement = true);
    bool isUsingDeclStart(bool inForHead = false) const;
    bool isAwaitUsingDeclStart(bool inForHead = false) const;
    bool parseUsingDecl(std::vector<ast::StmtPtr>& out, bool isAwait, bool isStatement = true);
    ast::StmtPtr parseReturn();
    ast::StmtPtr parseIf();
    ast::StmtPtr parseWhile();
    ast::StmtPtr parseDoWhile();
    ast::StmtPtr parseFor();
    ast::StmtPtr parseBreak();
    ast::StmtPtr parseContinue();
    ast::StmtPtr parseSwitch();
    // `label: statement`. Separate from the statement it fronts because the
    // label binds nothing and produces no value — it names a jump target, and
    // only for the statement it wraps (ECMA-262 14.13).
    ast::StmtPtr parseLabeled(StatementPosition position);
    // The binding target of a `for-in` / `for-of` head, which the two forms
    // spell identically: one declaration keyword and one name or pattern.
    struct ForBindingHead {
        bool isConst = false;
        bool isLet = false;
        bool isVar = false;
        bool isUsing = false;
        bool isAwaitUsing = false;
        std::string name;
        ast::PatternPtr pattern;
    };
    bool parseForBindingHead(ForBindingHead& head, bool hasDecl = true);
    ast::StmtPtr parseTry();
    ast::StmtPtr parseWith();
    ast::StmtPtr parseThrow();
    // --- parser_class.cpp: class bodies and private elements --------------
    struct ClassExtras;
    // `defaultName`, as for parseFunctionDecl: `export default class {}`. A
    // ClassDecl, or for a decorated class the VarDecl it becomes.
    ast::StmtPtr parseClass(const std::string& defaultName = "");
    ast::ExprPtr parseClassExpr();
    bool parseClassBodyCommon(const std::string& name, const ast::Expr* superClass,
                              const std::string& superName,
                              std::vector<ast::ClassMethod>& methods, Span span,
                              std::string& homeSuffix, ClassExtras& extras);

    // --- parser_decorators.cpp: decorators, accessors, assigned fields ----
    // What one class member was written with that ast::ClassMethod does not
    // hold: `index` is its place in the class's list.
    struct MemberExtras {
        size_t index = 0;
        std::vector<ast::ExprPtr> decorators;
        // Parameter decorators, each with its parameter's index.
        std::vector<std::pair<size_t, ast::ExprPtr>> params;
        ast::TypeNodePtr type;
        bool isAccessor = false;
        Span span;
    };
    struct ClassExtras {
        std::vector<ast::ExprPtr> decorators;
        std::vector<MemberExtras> members;
        std::vector<std::pair<size_t, ast::ExprPtr>> ctorParams;
        // Statements ahead of and behind the class in the arrow a decorated
        // class becomes, which `wrap` says this one is.
        std::vector<ast::StmtPtr> before;
        std::vector<ast::StmtPtr> after;
        bool wrap = false;
    };
    // Decorators read ahead of a `class`, waiting for it to be parsed, and
    // those of the parameter list just parsed.
    std::vector<ast::ExprPtr> pendingClassDecorators_;
    std::vector<std::pair<size_t, ast::ExprPtr>> paramDecorators_;
    // The runtime functions the file calls, and where the first call is.
    std::set<std::string> decoratorHelpers_;
    Span decoratorSpan_;
    bool parseDecorators(std::vector<ast::ExprPtr>& out);
    // `@d class`, `@d abstract class` and `@d export class`, cursor on the
    // `@`. Leaves the cursor on what follows the decorators.
    bool parseClassDecorators(bool allowExport);
    ast::ExprPtr memberKey(ast::ClassMethod& m, size_t index, ClassExtras& extras, Span span);
    ast::ExprPtr runtimeHelper(const char* name, Span span);
    void insertDecoratorImport(ast::Module& module);
    bool lowerClassElements(const std::string& className, std::vector<ast::ClassMethod>& methods,
                            ClassExtras& extras, Span span);
    bool lowerStandardElements(const std::string& className,
                               std::vector<ast::ClassMethod>& methods, ClassExtras& extras,
                               Span span);
    bool lowerLegacyElements(const std::string& className, std::vector<ast::ClassMethod>& methods,
                             ClassExtras& extras, Span span);
    ast::ExprPtr wrapDecoratedClass(std::unique_ptr<ast::ClassExpr> cls, ClassExtras& extras);
    bool assignClassFields(const std::string& className, std::vector<ast::ClassMethod>& methods,
                           Span span);

    // --- parser_jsx.cpp ---------------------------------------------------
    enum class JsxRuntimeName { Jsx, Jsxs, Fragment, JsxDev, CreateElement };
    SourceOptions options_;
    const SourceBuffer* sourceBuffer_ = nullptr;
    // Which JsxRuntimeNames the file calls, a bit each, and where the first
    // call is.
    uint32_t jsxRuntimeUsed_ = 0;
    Span jsxFirstSpan_;
    ast::ExprPtr jsxRuntimeRef(JsxRuntimeName which, Span span);
    void insertJsxImports(ast::Module& module);
    bool parseJsxTagName(std::string& spelled, ast::ExprPtr* type);
    bool parseJsxContainer(ast::ExprPtr& out, bool allowEmpty);
    bool parseJsxAttributes(std::vector<ast::ObjectProp>& props, ast::ExprPtr& key,
                            bool& keyAfterSpread);
    bool parseJsxChildren(const std::string& openName, Span openSpan,
                          std::vector<ast::ExprPtr>& children);
    ast::ExprPtr parseJsxElement();
    // One class body's private names. ECMA-262 15.7.1 states BOTH private-name
    // early errors over the whole ClassBody rather than over one element: a
    // duplicate is a duplicate wherever the two spellings are, and a reference
    // may stand ABOVE the declaration it resolves to (`m() { return this.#x }
    // #x = 1`). So the declared names are collected by a scan of the body's
    // tokens before any member is parsed, and the reference check consults
    // that set — which is also what makes an inner class's reference to an
    // OUTER private name resolve, since the stack is searched innermost first.
    struct PrivateNameScope {
        // Every name the body declares, `#` included. From the pre-scan, so it
        // is complete before the first member is parsed.
        std::vector<std::string> declared;
        // How each name is bound, filled in as the members are parsed. 15.7.1
        // admits one repetition and one only — a getter and a setter of the
        // same name, both static or both not — so counting the three kinds
        // separately is exactly the rule, and one flag would not be.
        struct Binding {
            std::string name;
            uint32_t getters = 0;
            uint32_t setters = 0;
            uint32_t others = 0;  // fields, methods, and anything else
            bool isStatic = false;
            Span first;
        };
        std::vector<Binding> bindings;
    };
    std::vector<PrivateNameScope> privateScopes_;
    // The declared names of the class body whose `{` is at `braceIndex`,
    // collected by walking its tokens. A `#x` at the body's OWN brace depth is
    // a declaration unless it is the `.#x` of a reference or the `#x` of
    // `#x in o`; anything deeper belongs to a nested body and is that body's
    // scan to make.
    void scanPrivateDeclarations(size_t braceIndex, PrivateNameScope& scope) const;
    // Records how `name` is bound in the innermost open class body, reporting
    // 15.7.1's duplicate error against `span`. False on a diagnosed error.
    bool declarePrivateName(const std::string& name, ast::AccessorKind accessor, bool isStatic,
                            Span span);
    // Is `name` declared by any class body currently open? The reference half
    // of 15.7.1 (AllPrivateIdentifiersValid).
    bool privateNameInScope(const std::string& name) const;
    // `.#x` / `?.#x`, with the `#x` token current. Appends the private member
    // link to `expr` and checks the reference. False on a diagnosed error.
    bool parsePrivateMemberLink(ast::ExprPtr& expr, bool optional);
    // `#x` where an expression may start, which 13.10.1 admits in exactly one
    // position: the left operand of `in`. Null on a diagnosed error.
    ast::ExprPtr parsePrivateNameOperand();
    ast::ExprPtr parseSuper();
    ast::ExprPtr parseCallersSuper(const Token& kw);
    bool parseParams(std::vector<ast::Param>& out);
    // `get k() {}` / `set k(v) {}`, with the `get`/`set` already consumed. One
    // copy for object literals and class bodies, because the only thing that
    // differs between them is the enumerability the RUNTIME gives the result —
    // the syntax is identical, including the arity rules ECMA-262 15.4.1 puts
    // on each half. Null on error.
    std::unique_ptr<ast::FunctionExpr> parseAccessorMember(ast::AccessorKind kind,
                                                           std::string& outName,
                                                           ast::ExprPtr* outKeyExpr = nullptr,
                                                           const std::function<ast::ExprPtr()>& parseKey = {});
    // `m(params) { body }`, with the NAME already consumed and the cursor on
    // the '('. The tail is the same production in an object literal and in a
    // class body (ECMA-262 15.4 MethodDefinition), so there is one copy;
    // what differs is what the caller does with the result.
    std::unique_ptr<ast::FunctionExpr> parseMethodTail(const std::string& name, Span nameSpan,
                                                       const std::string& homeName = "",
                                                       bool* usedSuper = nullptr);

    struct ObjectMethodSuperScopeGuard {
        Parser& p;
        SuperBindingKind savedKind;
        std::string savedHome;
        bool* savedUsed;
        bool savedInClass;
        std::string savedClassSuper;
        const ast::Expr* savedClassSuperExpr;

        ObjectMethodSuperScopeGuard(Parser& parser, const std::string& homeName, bool* usedSuper)
            : p(parser),
              savedKind(p.superBindingKind_),
              savedHome(p.currentHomeObjectName_),
              savedUsed(p.currentHomeObjectUsedSuper_),
              savedInClass(p.inClassMethod_),
              savedClassSuper(p.currentClassSuper_),
              savedClassSuperExpr(p.currentClassSuperExpr_) {
            p.superBindingKind_ = SuperBindingKind::ObjectLiteral;
            p.currentHomeObjectName_ = homeName;
            p.currentHomeObjectUsedSuper_ = usedSuper;
            p.inClassMethod_ = false;
            p.currentClassSuper_.clear();
            p.currentClassSuperExpr_ = nullptr;
        }
        ~ObjectMethodSuperScopeGuard() {
            p.superBindingKind_ = savedKind;
            p.currentHomeObjectName_ = savedHome;
            p.currentHomeObjectUsedSuper_ = savedUsed;
            p.inClassMethod_ = savedInClass;
            p.currentClassSuper_ = savedClassSuper;
            p.currentClassSuperExpr_ = savedClassSuperExpr;
        }
    };

    struct FunctionSuperScopeGuard {
        Parser& p;
        SuperBindingKind savedKind;
        std::string savedHome;
        bool* savedUsed;
        bool savedInClass;
        std::string savedClassSuper;
        const ast::Expr* savedClassSuperExpr;

        explicit FunctionSuperScopeGuard(Parser& parser)
            : p(parser),
              savedKind(p.superBindingKind_),
              savedHome(p.currentHomeObjectName_),
              savedUsed(p.currentHomeObjectUsedSuper_),
              savedInClass(p.inClassMethod_),
              savedClassSuper(p.currentClassSuper_),
              savedClassSuperExpr(p.currentClassSuperExpr_) {
            p.superBindingKind_ = SuperBindingKind::None;
            p.currentHomeObjectName_.clear();
            p.currentHomeObjectUsedSuper_ = nullptr;
            p.inClassMethod_ = false;
            p.currentClassSuper_.clear();
            p.currentClassSuperExpr_ = nullptr;
        }
        ~FunctionSuperScopeGuard() {
            p.superBindingKind_ = savedKind;
            p.currentHomeObjectName_ = savedHome;
            p.currentHomeObjectUsedSuper_ = savedUsed;
            p.inClassMethod_ = savedInClass;
            p.currentClassSuper_ = savedClassSuper;
            p.currentClassSuperExpr_ = savedClassSuperExpr;
        }
    };

    // --- parser_generator.cpp: generators ---------------------- The parameter
    // list and body of a generator, with the cursor on the '(' and the `*`
    // already consumed. `fn` comes back holding an ordinary body with `yield`
    // nodes in it, lifted so that every suspension stands at a statement
    // boundary. False on a diagnosed error.
    bool parseGeneratorTail(ast::FunctionExpr& fn);
    // `[ Symbol.iterator ]` as a class member name, the only computed key
    // bronze reads there, and the only one three.js's generators use. Returns
    // the KEY EXPRESSION with the cursor past the `]`, or null with the cursor
    // unmoved when the bracketed key is anything else.
    ast::ExprPtr matchSymbolIteratorKey();
    // A function being read, from its parameters to the end of its body. It
    // decides what `yield`, `await`, `arguments` and `super()` are in it: in
    // the PARAMETERS of a generator or an async function the operator is not
    // allowed and neither is a name of that spelling (15.5.1, 15.8.1), and
    // `enterBody` makes it an operator. An arrow keeps what the code around
    // it says of `arguments` and `super()`; every other form begins afresh.
    enum class FunctionForm : uint8_t { Arrow, Function };
    struct FunctionScope {
        Parser& p;
        const bool savedInBody;
        const bool savedInAsync;
        const NameRules savedRules;
        const bool isGenerator;
        const bool isAsync;
        FunctionScope(Parser& parser, FunctionForm form, bool generator, bool async)
            : p(parser),
              savedInBody(parser.inGeneratorBody_),
              savedInAsync(parser.inAsyncBody_),
              savedRules(parser.nameRules_),
              isGenerator(generator),
              isAsync(async) {
            if (form == FunctionForm::Function) {
                p.nameRules_ = NameRules{};
                p.nameRules_.hasNewTarget = true;
            }
            p.nameRules_.yieldReserved |= generator;
            p.nameRules_.awaitReserved |= async;
            p.inGeneratorBody_ = false;
            p.inAsyncBody_ = false;
            ++p.functionDepth_;
        }
        void enterBody() {
            p.nameRules_.yieldReserved = isGenerator;
            p.nameRules_.awaitReserved = isAsync;
            p.nameRules_.inStaticBlock = false;
            p.nameRules_.returnBarred = false;
            p.inGeneratorBody_ = isGenerator;
            p.inAsyncBody_ = isAsync;
        }
        ~FunctionScope() {
            p.nameRules_ = savedRules;
            p.inGeneratorBody_ = savedInBody;
            p.inAsyncBody_ = savedInAsync;
            --p.functionDepth_;
        }
        FunctionScope(const FunctionScope&) = delete;
        FunctionScope& operator=(const FunctionScope&) = delete;
    };
    // `yield`, `yield <expr>` and `yield* <expr>` under the cursor.
    // Null on a diagnosed error.
    ast::ExprPtr parseYieldExpr();

    // --- parser_async.cpp: async functions and `await` -------------------
    // Is the cursor on the `async` that MODIFIES what follows? True for
    // `async function`, `async x =>` and `async (…) =>` with no line
    // terminator after `async` (ECMA-262 15.8.1 / 15.9.1 forbid one there);
    // false for every other `async`, which stays the ordinary identifier it
    // is — `async()`, `let async = 1`, `async` alone before a newline.
    bool asyncModifiesFunction() const;
    bool asyncModifiesArrow() const;
    // `async function f() {}` as a declaration / an expression, with the
    // cursor ON `async`. Null (or false) on a diagnosed error; `async
    // function*` is refused by name inside.
    ast::StmtPtr parseAsyncFunctionDecl(bool isExported, const std::string& defaultName = "");
    ast::ExprPtr parseAsyncFunctionExpr();
    // `async x => …` / `async (a, b) => …`, cursor on `async`.
    ast::ExprPtr parseAsyncArrow();
    // The parameter list and body shared by every async form: parses the
    // body with `await` an operator. Cursor on `(`.
    bool parseAsyncFnTail(ast::FunctionExpr& fn);
    // `await <UnaryExpression>` with the cursor on `await`, inside an async
    // body only. Null on a diagnosed error.
    ast::ExprPtr parseAwaitExpr();
    // The arrow lookahead `looksLikeArrow` runs, started `offset` tokens
    // ahead of the cursor — which is what `async (…) =>` needs, since the
    // `async` itself is still under the cursor when the question is asked.
    bool looksLikeArrowFrom(size_t offset) const;
    // `async m(params) { body }` with the NAME already consumed — the async
    // MethodDefinition tail an object literal and a class body share, the
    // same seam parseMethodTail is one method for. `clearSuper` is the
    // object-literal half of that seam: a literal's method must not inherit
    // the enclosing class's `super`, a class's must keep it.
    // `defSpan` is the `async` keyword's, which is where the method's SOURCE
    // TEXT begins even though its name is already consumed.
    std::unique_ptr<ast::FunctionExpr> parseAsyncMethodTail(const std::string& name,
                                                            Span defSpan, bool clearSuper,
                                                            bool isGenerator = false,
                                                            const std::string& homeName = "",
                                                            bool* usedSuper = nullptr);

    // --- parser_strict.cpp: the Directive Prologue and the early errors -----
    // Restores `strict_` on the way out of a body that may have raised it.
    // Strictness only ever goes UP on the way in — a `"use strict"` prologue,
    // a class body — so a sloppy function written after a strict sibling would
    // otherwise inherit its neighbour's mode.
    struct StrictScopeGuard {
        Parser& p;
        bool saved;
        explicit StrictScopeGuard(Parser& parser) : p(parser), saved(parser.strict_) {}
        ~StrictScopeGuard() { p.strict_ = saved; }
    };
    // Whether the Directive Prologue at the cursor (ECMA-262 11.2.2) selects
    // strict mode. Consumes nothing: the directives are ordinary
    // ExpressionStatements and are parsed as such afterwards. The prologue has
    // to be read BEFORE the body, because it decides which early errors the
    // body's own statements are subject to.
    bool prologueSelectsStrict() const;
    // `globalThis.<classicScriptMarker_> = ...;`, the statement bro puts
    // before each script of a joined unit.
    bool isClassicScriptMarker(const ast::Stmt* s) const;
    // A function BODY: a braced StatementList that has a Directive Prologue,
    // which is the one thing an ordinary block does not have. `outStrict` is
    // the strictness of the body — the enclosing code's, raised by the
    // prologue — and is what the FunctionExpr/FunctionDecl node records.
    std::vector<ast::StmtPtr> parseFunctionBody(bool& outStrict);
    // The early errors about a name, each called after the rule it enforces.
    //
    // A BINDING name (12.7.2 / 13.15.1): in strict code `eval` and `arguments`
    // may not be bound, and no reserved word may be anywhere. `role` names the
    // position for the diagnostic ("parameter", "variable").
    bool checkBindingName(std::string_view name, Span span, const char* role);
    bool checkLabelName(const Token& name);
    // An identifier REFERENCE: what is reserved here — the nine
    // future reserved words in strict code, `yield` and `await` where they are
    // operators, `arguments` in a class field — and nothing else: `eval` is
    // legal to read, and illegal only as a target.
    bool checkIdentifierName(std::string_view name, Span span);
    // A function's own name, once its body has said whether it is strict.
    bool checkFunctionName(std::string_view name, Span span, bool bodyStrict);
    bool checkClassElementNames(const std::vector<ast::ClassMethod>& methods, Span classSpan);
    ast::ExprPtr parseFieldInitializer();
    // An assignment or update TARGET (13.15.1): `eval` and `arguments`.
    bool checkStrictAssignmentTarget(const ast::Expr& target);
    // A parameter list, once the body's strictness is known: duplicates
    // (15.1.2 / 15.2.1), and every name through checkBindingName. Run
    // after the body because a function's own `"use strict"` is what makes its
    // parameter list subject to the rule.
    bool checkStrictParams(const std::vector<ast::Param>& params, bool bodyStrict);

    // --- parser_pattern.cpp: binding patterns ---------------- A pattern where
    // the grammar spells one: a declarator, a parameter, a for-of head. Null on
    // a diagnosed error.
    ast::PatternPtr parsePattern();
    ast::PatternPtr parseArrayPattern();
    ast::PatternPtr parseObjectPattern();
    // The target half of one element — a name or a nested pattern — filled
    // into `elem`. False on a diagnosed error.
    bool parsePatternTarget(ast::PatternElement& elem);
    // ECMA-262 13.15.5's refinement: an ArrayLiteral or ObjectLiteral on the
    // left of `=` was covering an AssignmentPattern all along, and this is
    // the point the `=` reveals it. The parser owns both trees, so the nodes
    // MOVE across rather than being copied or re-parsed.
    ast::PatternPtr patternFromLiteral(ast::ExprPtr expr);
    // The token index just past the binding target that starts at `at` — a
    // name, or a bracketed/braced pattern. `for (const [k, v] of ...)` needs
    // it: the token that decides between a `for`, a `for-in` and a `for-of`
    // sits after a group of unbounded length.
    size_t skipBindingTarget(size_t at) const;
    // A `for` head with no declaration keyword whose target is not a plain
    // name — `for (o.a of xs)`, `for ([o.b, c] in obj)` — is an ASSIGNMENT
    // head (14.7.5.1, lhsKind assignment). The first answers whether the
    // tokens from the cursor are one LeftHandSideExpression followed by `in`
    // or `of`; the second parses such a loop, `kw` being its `for`.
    bool isAssignmentForHead() const;
    bool checkNoInInForInit();
    ast::StmtPtr parseForAssignmentHead(const Token& kw, bool isAwait);
    std::vector<ast::StmtPtr> parseBlock();
    std::vector<ast::StmtPtr> parseBlockOrSingleStmt(StatementPosition position = StatementPosition::Body);
    // --- parser_type*.cpp: TypeScript types ------------------------------
    // A type, as a tree (ast/type.h). Null on a diagnosed error.
    // `inArrowReturn` is set for an arrow function's return annotation, where
    // `(a): (T) => body` must leave the `=>` to the arrow.
    ast::TypeNodePtr parseTypeAnnotation(bool inArrowReturn = false);
    // `<T extends C = D, …>`, cursor on the `<`. Each name is declared as a
    // type parameter in the current type scope, which the caller opened for
    // the generic. `out` receives the parameters when the caller keeps them.
    bool parseTypeParams(std::vector<ast::TypeParameter>* out = nullptr);
    // `<A, B>` after a type name or an `extends` expression, cursor on `<`.
    bool parseTypeArguments(std::vector<ast::TypeNodePtr>& out);
    bool matchTypeGreater();
    bool expectTypeGreater(const char* what);
    bool tryConsumeTypeArgsForCall();
    // Declares `name` in the current type scope as `kind` (an
    // ast::TypeDeclKind bit), merging with a declaration of the same name
    // already there (an interface into a class, a namespace into an enum).
    // Returns the declaration, which the caller may fill in further, or null
    // when there is no scope to declare it in.
    ast::TypeDeclPtr declareType(const std::string& name, uint8_t kind);
    // What a class declaration's `extends` clause names (TypeDecl::heritage).
    void setClassHeritage(const ast::TypeDeclPtr& decl, const ast::Expr* superClass,
                          const std::string& superName, const ast::TypeScope* scope);
    ast::TypeScope* currentTypeScope() const {
        return typeScopes_.empty() ? nullptr : typeScopes_.back();
    }
    // Opens a type scope for the extent of the guard: a block, a function, a
    // class, a generic declaration.
    struct TypeScopeGuard {
        Parser& p;
        bool pushed = false;
        explicit TypeScopeGuard(Parser& parser);
        ~TypeScopeGuard();
        TypeScopeGuard(const TypeScopeGuard&) = delete;
        TypeScopeGuard& operator=(const TypeScopeGuard&) = delete;
    };
    // The grammar's levels, loosest first (parser_type.cpp). `inArrowReturn`
    // is carried down to the function types a primary may start.
    ast::TypeNodePtr parseTypeUnion(bool inArrowReturn);
    ast::TypeNodePtr parseTypeIntersection(bool inArrowReturn);
    ast::TypeNodePtr parseTypeOperand(bool inArrowReturn);
    ast::TypeNodePtr parseTypePrimary(bool inArrowReturn);
    ast::TypeNodePtr parseTypeReference();
    ast::TypeNodePtr parseTypeQuery();
    ast::TypeNodePtr parseImportType();
    ast::TypeNodePtr parseTemplateLiteralType();
    // parser_type_members.cpp: the bracketed forms.
    ast::TypeNodePtr parseParenOrFunctionType(bool inArrowReturn);
    ast::TypeNodePtr parseFunctionType(bool inArrowReturn);
    ast::TypeNodePtr parseTupleType();
    ast::TypeNodePtr parseObjectOrMappedType();
    bool isMappedTypeStart() const;
    ast::TypeNodePtr parseMappedType(Span start);
    bool parseTypeMember(ast::TypeMember& out);
    bool parseSignatureTail(ast::TypeMember& out);
    // A function type's or a signature's parameter list, cursor past the `(`
    // and left on the `)`.
    bool parseTypeFnParams(std::vector<ast::TypeFnParam>& out);
    bool isTypeAliasDeclStart() const;
    bool isInterfaceDeclStart() const;
    bool isEnumDeclStart() const;
    bool isNamespaceDeclStart() const;
    bool isDeclareStmtStart() const;
    bool isAbstractClassDeclStart() const;
    // Both put the declared name in `outName` when the caller exports it.
    bool parseTypeAliasDecl(std::string* outName = nullptr);
    bool parseInterfaceDecl(std::string* outName = nullptr);
    // --- parser_ts_enum.cpp / parser_ts_namespace.cpp ----------------------
    // Both append the JavaScript TypeScript emits for the declaration to
    // `out`, the statement list of the scope it is declared in, which is also
    // where they look for an earlier declaration of the same name to merge
    // with. `exportInto` is the parameter of the enclosing namespace's body
    // when the declaration is `export`ed from one: its object then lives on
    // that namespace (`ns.E`) rather than in a binding of its own.
    bool parseEnumDecl(std::vector<ast::StmtPtr>& out, std::string* outName = nullptr,
                       const std::string* exportInto = nullptr);
    bool parseNamespaceDecl(std::vector<ast::StmtPtr>& out, std::string* outName = nullptr,
                            const std::string* exportInto = nullptr);
    // One `namespace A.B.C { … }` level: `segments[index]` is the namespace
    // this call builds, and the levels below it are its only member.
    bool parseNamespaceLevel(const std::vector<std::string>& segments, size_t index,
                             std::vector<ast::StmtPtr>& out, const std::string* exportInto,
                             Span startSpan, bool& outEmitted);
    // The namespace body's statements, cursor past the `{`, up to and
    // including the `}`. `param` is the body's namespace object; the names
    // the body exports as variables go to `qualified`.
    bool parseNamespaceBody(std::vector<ast::StmtPtr>& body, const std::string& param,
                            std::set<std::string>& qualified, bool& outInstantiated);
    // One enum block's members, kept so that a later block of the same enum
    // in the same scope — TypeScript's declaration merging — can fold the
    // constants it names and qualify the rest.
    struct EnumRecord {
        const std::vector<ast::StmtPtr>* scope = nullptr;
        // The first statement the first block emitted. A record is live only
        // while that statement is still in `scope`, which is what keeps a
        // record from a scope that has ended from matching a new one that
        // happens to reuse its address.
        const ast::Stmt* marker = nullptr;
        std::string name;
        // The binding the first block declared, when it declared one.
        ast::VarDecl* decl = nullptr;
        std::vector<std::string> members;
        std::unordered_map<std::string, double> numbers;
        std::unordered_map<std::string, std::string> strings;
    };
    std::vector<EnumRecord> enumRecords_;
    // parser_ts_params.cpp: a constructor's `this.x = x` for each parameter
    // property, placed after its super() call, and then a call of the private
    // method `fieldsMethod` when one is named. False on a diagnosed error.
    bool insertParameterProperties(ast::FunctionExpr& ctor, const std::string& fieldsMethod = "");
    EnumRecord* findEnumRecord(const std::vector<ast::StmtPtr>& scope, const std::string& name);
    // `declare …`. `outTypeName` receives the type the statement declares
    // (a `declare class`, `declare type`, …) so that `export declare` can
    // export it; it is left empty for the forms that declare none.
    bool parseDeclareStmt(std::string* outTypeName = nullptr);
    // The characters a string literal denotes, escapes resolved (see the
    // definition: the lexer finds the literal's end, the parser decides what
    // it means).
    std::string decodeStringLiteral(std::string_view raw, Span span, bool isTemplate = false);
    // The same, with a malformed escape told in `error` instead of diagnosed.
    std::string decodeEscapes(std::string_view raw, bool isTemplate, std::string& error) const;
    // The Number a NumericLiteral denotes, radix prefixes and separators
    // resolved (see the definition: the lexer finds the literal's end, the
    // parser decides what it means). False on a diagnosed error.
    bool decodeNumericLiteral(std::string_view raw, Span span, double& out);
    // Does this NumericLiteral token carry the BigInt suffix? The one question
    // that decides WHICH node a numeric token becomes, asked in the two places
    // that build one so neither can guess.
    static bool hasBigIntSuffix(std::string_view raw);
    // The digits a BigIntLiteral denotes, cleaned for StringToBigInt: `n` and
    // separators removed, radix prefix kept. False on a diagnosed error — and
    // the errors are the whole point, since 12.9.3's BigIntLiteralSuffix
    // attaches only to an INTEGER (`1.5n` and `1e3n` are not literals) and
    // never to a legacy octal (`0123n`).
    bool decodeBigIntLiteral(std::string_view raw, Span span, std::string& out);
    ast::ExprPtr parseTemplateLiteral(bool tagged = false);
    // `/ab+/gi`. Splits the one token into its pattern and its flags and
    // COMPILES the pattern, so a malformed regular expression is a compile
    // error at the position it was written rather than a hard error the first
    // time the line runs.
    ast::ExprPtr parseRegExpLiteral();
    bool looksLikeArrow() const;
    ast::ExprPtr parseArrowFunction();

    // The expression grammar, loosest production first. `parseExpr` is
    // ECMA-262's *Expression* and admits the comma operator; `parseAssign` is
    // *AssignmentExpression* and does not. Every position the spec spells
    // AssignmentExpression — an argument, an array element, a property value, a
    // declarator initializer, a ternary arm, the right side of an assignment —
    // calls the latter, which is what keeps `f(a, b)` a two-argument call.
    ast::ExprPtr parseExpr();
    ast::ExprPtr parseAssign();
    ast::ExprPtr parseConditional();
    ast::ExprPtr parseBinary(int minPrecedence);
    ast::ExprPtr parseUnaryPrefix();
    ast::ExprPtr parseUnaryPostfix();
    ast::ExprPtr parsePostfixOps(ast::ExprPtr expr);
    // One `.name` / `[expr]` link, appended in place (see the definition:
    // the suffix chain and a `new` callee share it).
    bool parseMemberLink(ast::ExprPtr& expr);
    ast::ExprPtr parseNew();
    ast::ExprPtr parseNewCore();
    ast::ExprPtr parseNewCallee();
    bool parseTemplateLink(ast::ExprPtr& tag);
    ast::ExprPtr parsePrimary();
    // Parses "expr, expr, ..." up to and including the closing ')' (the
    // caller has already consumed the opening '('). False on error.
    bool parseArgumentList(std::vector<ast::ExprPtr>& args);
    ast::ExprPtr parseObjectLit();
    ast::ExprPtr parseArrayLit();
    ast::ExprPtr parseFunctionExpr();
};

}  // namespace bronze
