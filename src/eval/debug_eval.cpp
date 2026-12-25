// The evaluator's half of the debugger (embed/embed_debug.h): an expression
// typed at a stopped frame becomes a function over an object that holds the
// frame's names, by rewriting where the text mentions them.

#include <algorithm>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ast/mutate.h"
#include "ast/queries.h"
#include "embed/embed_debug.h"
#include "eval/eval_internal.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "runtime/exception.h"
#include "runtime/gc.h"

namespace bronze::eval::detail {

namespace {

constexpr const char* kScopeParameter = "__bronze_scope";

using Names = std::set<std::string>;

void addPatternNames(const ast::BindingPattern* pattern, Names& out) {
    if (!pattern) return;
    for (const std::string& n : ast::patternBoundNames(*pattern)) out.insert(n);
}

// Every name declared in a function's statements, at any depth of block but
// not in a function inside it.
class Declared : public ast::Mutator {
public:
    explicit Declared(Names& out) : out_(out) {}

    void expr(ast::ExprPtr&) override {}
    void stmt(ast::StmtPtr& s) override {
        if (!s) return;
        if (const auto* f = dynamic_cast<const ast::FunctionDecl*>(s.get())) {
            out_.insert(f->name);
            return;
        }
        if (const auto* c = dynamic_cast<const ast::ClassDecl*>(s.get())) {
            out_.insert(c->name);
            return;
        }
        if (const auto* d = dynamic_cast<const ast::VarDecl*>(s.get())) {
            add(d->name, d->pattern.get());
        } else if (const auto* in = dynamic_cast<const ast::ForInStmt*>(s.get())) {
            if (in->isConst || in->isLet || in->isVar) add(in->name, in->pattern.get());
        } else if (const auto* of = dynamic_cast<const ast::ForOfStmt*>(s.get())) {
            if (of->isConst || of->isLet || of->isVar || of->isUsing || of->isAwaitUsing) {
                add(of->name, of->pattern.get());
            }
        } else if (const auto* attempt = dynamic_cast<const ast::TryStmt*>(s.get())) {
            add(attempt->catchName, attempt->catchPattern.get());
        }
        children(*s);
    }

private:
    void add(const std::string& name, const ast::BindingPattern* pattern) {
        if (!name.empty()) out_.insert(name);
        addPatternNames(pattern, out_);
    }
    Names& out_;
};

struct Replacement {
    uint32_t begin = 0;
    uint32_t end = 0;
    std::string text;
};

// Finds the free mentions of names the frame has.
class Mentions : public ast::Mutator {
public:
    Mentions(std::string_view text, const std::function<bool(const std::string&)>& known)
        : text_(text), known_(known) {}

    std::vector<Replacement> replacements;
    Names used;
    std::string error;

    void program(std::vector<ast::StmtPtr>& body) {
        Names own;
        Declared(own).list(body);
        shadows_.push_back(std::move(own));
        list(body);
    }

    void expr(ast::ExprPtr& e) override {
        if (!e) return;
        if (const auto* id = dynamic_cast<const ast::Ident*>(e.get())) {
            mention(*id, false, false);
            return;
        }
        if (auto* call = ast::nodeAs<ast::Call*>(e.get())) {
            if (const auto* id = dynamic_cast<const ast::Ident*>(call->callee.get())) mention(*id, true, false);
            else expr(call->callee);
            for (ast::ExprPtr& arg : call->args) expr(arg);
            return;
        }
        if (auto* tagged = ast::nodeAs<ast::TaggedTemplate*>(e.get())) {
            if (const auto* id = dynamic_cast<const ast::Ident*>(tagged->tag.get())) {
                mention(*id, true, false);
                for (ast::ExprPtr& part : tagged->templateLit->exprs) expr(part);
                return;
            }
        }
        if (auto* object = ast::nodeAs<ast::ObjectLit*>(e.get())) {
            for (ast::ObjectProp& prop : object->props) {
                expr(prop.keyExpr);
                const auto* id = prop.shorthand ? dynamic_cast<const ast::Ident*>(prop.value.get()) : nullptr;
                if (id) mention(*id, false, true);
                else expr(prop.value);
            }
            return;
        }
        children(*e);
    }

    void element(ast::PatternElement& element) override {
        // `[a, b] = pair` has its names in the pattern; a declaration's are
        // the text's own.
        if (!element.name.empty() && isFree(element.name)) {
            error = "assign to '" + element.name + "' by itself: a pattern cannot write the frame's variables";
        }
        Mutator::element(element);
    }

    void function(ast::FunctionExpr& fn) override { inFunction(fn.params, fn.body, [&] { Mutator::function(fn); }); }
    void function(ast::FunctionDecl& fn) override { inFunction(fn.params, fn.body, [&] { Mutator::function(fn); }); }

private:
    template <typename Walk>
    void inFunction(const std::vector<ast::Param>& params, std::vector<ast::StmtPtr>& body, Walk walk) {
        Names own;
        for (const ast::Param& p : params) {
            if (!p.name.empty()) own.insert(p.name);
            addPatternNames(p.pattern.get(), own);
        }
        Declared(own).list(body);
        shadows_.push_back(std::move(own));
        walk();
        shadows_.pop_back();
    }

    bool isFree(const std::string& name) const {
        for (const Names& s : shadows_) {
            if (s.count(name)) return false;
        }
        return known_(name);
    }

    void mention(const ast::Ident& id, bool called, bool shorthand) {
        if (!isFree(id.name)) return;
        if (text_.substr(id.span.begin, id.name.size()) != id.name) {
            error = "'" + id.name + "' is written with an escape";
            return;
        }
        used.insert(id.name);
        std::string to = std::string(kScopeParameter) + "." + id.name;
        // Called as a function, not as a method of the object.
        if (called) to = "(0, " + to + ")";
        if (shorthand) to = id.name + ": " + to;
        replacements.push_back({id.span.begin, id.span.begin + static_cast<uint32_t>(id.name.size()), std::move(to)});
    }

    std::string_view text_;
    const std::function<bool(const std::string&)>& known_;
    std::vector<Names> shadows_;
};

std::unique_ptr<ast::Module> parse(const std::string& text, std::string& error) {
    const SourceBuffer buffer("<debugger expression>", text);
    DiagnosticSink diags;
    auto tokens = Lexer(buffer, diags).lex();
    std::unique_ptr<ast::Module> module;
    if (!diags.hasErrors()) module = Parser(std::move(tokens), diags).parseModule("<debugger expression>", true);
    if (module && !diags.hasErrors()) return module;
    for (const Diagnostic& d : diags.all()) {
        if (d.severity == Severity::Error) {
            error = d.message;
            break;
        }
    }
    return nullptr;
}

// Where an expression statement starts: an expression's span leaves out the
// parentheses it opens with.
uint32_t statementStart(const std::string& text, uint32_t begin) {
    for (uint32_t at = begin; at > 0;) {
        const char c = text[--at];
        if (c == '(') begin = at;
        else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
    }
    return begin;
}

bool rewrite(std::string_view text, const std::function<bool(const std::string&)>& known, embed::debug::Snippet& out,
             std::string& error) {
    // An expression first, so that `{ a, b }` is an object.
    std::string source = "(" + std::string(text) + "\n)";
    std::string ignored;
    std::unique_ptr<ast::Module> module = parse(source, ignored);
    const bool expression = module && module->body.size() == 1 &&
                            dynamic_cast<const ast::ExprStmt*>(module->body.front().get()) != nullptr;
    if (!expression) {
        source = std::string(text) + "\n";
        module = parse(source, error);
        if (!module) return false;
    }
    Mentions mentions(source, known);
    mentions.program(module->body);
    if (!mentions.error.empty()) {
        error = mentions.error;
        return false;
    }
    std::vector<Replacement>& all = mentions.replacements;
    if (expression) {
        all.push_back({0, 0, "return "});
    } else if (!module->body.empty()) {
        if (const auto* last = dynamic_cast<const ast::ExprStmt*>(module->body.back().get())) {
            const uint32_t begin = statementStart(source, last->span.begin);
            all.push_back({begin, begin, "return "});
        }
    }
    // From the end, so that what is before keeps its place; an insertion
    // before a replacement at the same place.
    std::stable_sort(all.begin(), all.end(), [](const Replacement& a, const Replacement& b) {
        return a.begin != b.begin ? a.begin > b.begin : a.end > b.end;
    });
    for (const Replacement& r : all) source.replace(r.begin, r.end - r.begin, r.text);
    out.source = std::string("(function (") + kScopeParameter + ") { \"use strict\";\n" + source + "})";
    out.names.assign(mentions.used.begin(), mentions.used.end());
    return true;
}

embed::CallResult run(const std::string& source, const std::string& name) {
    ShadowStackFrame frame;
    const std::unique_ptr<CompiledScript> script = compileScript(source, EvalOptions{.filename = name});
    if (!script->success || !script->program) {
        return embed::catchThrow([&]() -> Value { return runtime::rtThrowSyntaxError(script->errorMessage); });
    }
    // Its functions may be kept anywhere, and no epoch lets the program go.
    const std::shared_ptr<BrassTieredProgram> program = script->program;
    retainProgram(program);
    Value thrown;
    if (runtime::rtTryCatch([&] { (void)program->run(); }, thrown)) return {thrown, true};
    const embed::GlobalValue result = embed::globalValue(script->resName);
    const embed::GlobalValue global = embed::globalValue("globalThis");
    if (global.found) embed::deleteProperty(global.value, script->resName);
    return {result.found ? result.value : embed::undefined(), false};
}

constexpr embed::debug::SnippetCompiler kSnippetCompiler{&rewrite, &run};

}  // namespace

void installSnippetCompiler() { embed::debug::setSnippetCompiler(&kSnippetCompiler); }

}  // namespace bronze::eval::detail
