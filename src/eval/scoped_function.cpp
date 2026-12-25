#include "eval/scoped_function.h"

#include <memory>
#include <vector>

#include "ast/ast.h"
#include "lex/lexer.h"
#include "parse/parser.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "support/diagnostics.h"
#include "support/source.h"

namespace bronze::eval {

namespace {

// Whether `text`, a function in parentheses, is that and nothing more: a body
// may not close the function's braces and go on.
bool isOneFunction(const std::string& text, const std::string& filename, std::string& error) {
    const SourceBuffer buffer(filename, text);
    DiagnosticSink diags;
    auto tokens = Lexer(buffer, diags).lex();
    std::unique_ptr<ast::Module> module;
    if (!diags.hasErrors()) module = Parser(std::move(tokens), diags).parseModule(filename);
    for (const Diagnostic& d : diags.all()) {
        if (d.severity != Severity::Error) continue;
        error = d.message;
        return false;
    }
    const auto* only = module && module->body.size() == 1
                           ? dynamic_cast<const ast::ExprStmt*>(module->body.front().get())
                           : nullptr;
    if (only && dynamic_cast<const ast::FunctionExpr*>(only->expr.get())) return true;
    error = "Unexpected token '}'";
    return false;
}

}  // namespace

embed::CallResult compileScopedFunction(std::string_view name, std::string_view params, std::string_view body,
                                        std::span<const Value> scopes, const EvalOptions& options) {
    ShadowStackFrame frame;
    std::vector<embed::Persistent> kept;
    kept.reserve(scopes.size());
    for (const Value v : scopes) kept.emplace_back(v);

    const std::string function = "function " + std::string(name) + "(" + std::string(params) + "\n) {\n" +
                                 std::string(body) + "\n}";
    std::string error;
    if (!isOneFunction("(" + function + ")", options.filename, error)) {
        return embed::catchThrow([&]() -> Value { return runtime::rtThrowSyntaxError(error); });
    }

    // The parameters' names are the compiler's own, which no object is asked
    // for (parse/with_scope.h).
    std::string source = "(function (";
    std::string opened;
    std::string closed;
    for (size_t i = 0; i < kept.size(); ++i) {
        const std::string scope = "__bronze_scope" + std::to_string(i);
        source += (i == 0 ? "" : ", ") + scope;
        opened += "with (" + scope + ") { ";
        closed += " }";
    }
    source += ") { " + opened + "return " + function + ";" + closed + " })";

    const embed::CallResult made = evalScript(source, options);
    if (made.thrown) return made;
    const embed::Persistent factory(made.value);
    std::vector<Value> args;
    args.reserve(kept.size());
    for (const embed::Persistent& p : kept) args.push_back(p.get());
    return embed::call(factory.get(), embed::undefined(), args);
}

}  // namespace bronze::eval
