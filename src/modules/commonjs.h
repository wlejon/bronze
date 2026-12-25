#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.h"
#include "lex/token.h"
#include "support/diagnostics.h"
#include "support/source.h"

// CommonJS modules, as module-graph files. Such a file's text becomes the body
// of a function that runs the first time something requires it:
//
//     var *module*;
//     function *require*() { if (*module*) return *module*.exports; … }
//     function require(id) { switch (id) { case "./a": return require("./a"); … } }
//
// Everything the file is to the rest of the program is `*require*`: the linker
// turns each `require("./a")` into a call of the target's, and an ES module
// that imports the file runs it at the file's place in evaluation order. A
// file nothing requires at run time never runs, and a cycle sees the unfinished
// exports, both as in node.
//
// JSON, text and byte modules are the same thing with a generated body, so
// `require("./data.json")` and an import of it hold one value.
namespace bronze::modules {

struct Graph;
struct ModuleFile;

struct RequireTarget {
    bool found = false;
    uint16_t module = 0;
    std::string error;  // when not found: what the run-time error says
};

struct CommonJsFile {
    // `require("…")` specifiers in source order, each once.
    std::vector<std::string> specifiers;
    std::map<std::string, RequireTarget> targets;
    // Export names the text assigns, and the specifiers whose exports it
    // passes on (`module.exports = require("./x")`).
    std::vector<std::string> names;
    std::vector<std::string> reexports;
    // A generated module (JSON, text, bytes): `default` is its only export.
    bool data = false;
    // What a `browser` map puts in place of a file it says to leave out: any
    // name asked of it is undefined.
    bool empty = false;
    // An earlier unit of the realm ran it; `*require*` reads the registry.
    bool published = false;
    // An ES module, or the program's start, runs it at its place in
    // evaluation order; otherwise only a require() does.
    bool evaluated = false;
};

// Generated tokens and the text they view, which must outlive the parse. A
// `bz_name` in the source becomes `*name*`, which no program can spell, and
// every span is the start of the file the tokens are spliced into.
struct SyntheticTokens {
    std::vector<Token> tokens;  // without an EndOfFile
    std::unique_ptr<SourceBuffer> buffer;
    std::unique_ptr<std::deque<std::string>> names;
};
SyntheticTokens lexSynthetic(const std::string& source, uint16_t fileId, DiagnosticSink& diags);

// `text` as a JavaScript string literal, quotes included.
std::string jsStringLiteral(std::string_view text);

// An `import` or `export` declaration, or `import.meta`: what makes a file an
// ES module whatever its extension says.
bool hasModuleSyntax(const std::vector<Token>& tokens);

// `require("…")`, `module.exports` or `exports.x`. Outside a package a file
// that asks `typeof module` first is a script written for browsers too, and
// one that declares such a name itself means its own; both are left scripts.
bool usesCommonJs(const std::vector<Token>& tokens, bool inPackage);

// `process.env.NODE_ENV` as the string a bundler would put there, and the
// branches of `if ("production" === "production")` that leaves dead emptied,
// so that a package's development build is not compiled beside its production
// one.
void foldNodeEnv(std::vector<Token>& tokens, bool development);

// Turns a TypeScript file whose only imports and exports are
// `import x = require("y")` and `export = v` into the CommonJS file those
// stand for. False, and `tokens` as they were, for any other file.
bool rewriteTypeScriptCommonJs(std::vector<Token>& tokens);

void scanCommonJs(const std::vector<Token>& tokens, CommonJsFile& out);

// The file's tokens inside the wrapper above. `main` makes the module
// `require.main`. The two halves keep the generated text alive.
std::vector<Token> wrapCommonJs(std::vector<Token> file, const CommonJsFile& info,
                                const std::string& path, uint16_t fileId, bool main,
                                std::vector<SyntheticTokens>& keep, DiagnosticSink& diags);

// `module.exports = …;` for a data module's text.
enum class DataKind : uint8_t { Json, Text, Bytes };
std::string dataModuleSource(DataKind kind, std::string_view text);

// After the whole graph is loaded: gives every CommonJS file an ES module
// imports its export declarations and the statements that run it. The names
// are the ones its text assigns and the ones its importers ask for.
bool finishCommonJs(Graph& graph, DiagnosticSink& diags);

}  // namespace bronze::modules
