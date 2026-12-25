// Building a CommonJS file's module (commonjs.h): the wrapper around its text,
// and the exports an ES module sees.

#include "modules/commonjs.h"

#include <algorithm>
#include <set>

#include "lex/lexer.h"
#include "modules/graph.h"
#include "parse/parser.h"

namespace bronze::modules {

namespace {

// Escapes for a byte below 0x20, or any byte of a data module.
void appendHexEscape(std::string& out, unsigned char c) {
    static constexpr char kHex[] = "0123456789abcdef";
    out += "\\x";
    out += kHex[c >> 4];
    out += kHex[c & 15];
}

std::string directoryOf(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? "." : path.substr(0, slash);
}

std::string wrapperHead(const CommonJsFile& info, const std::string& path, bool main) {
    const std::string file = jsStringLiteral(path);
    std::string src = "var bz_module;\n";

    // A run-time specifier reaches what the file's own literals name.
    src += "function require(bz_id) { switch (bz_id) {";
    for (const std::string& s : info.specifiers) {
        const std::string literal = jsStringLiteral(s);
        src += " case " + literal + ": return require(" + literal + ");";
    }
    src += " default: return bz_missing(bz_id); } }\n";
    src += "function bz_resolve(bz_id) { switch (bz_id) {";
    for (const std::string& s : info.specifiers) {
        const auto target = info.targets.find(s);
        if (target != info.targets.end() && !target->second.found) continue;
        const std::string literal = jsStringLiteral(s);
        src += " case " + literal + ": return bz_where(" + literal + ");";
    }
    src += " default: return bz_missing(bz_id, undefined, true); } }\n";

    // A name no file answers for may be one the host has (`fs`): its own
    // `require` is asked, and only what that has not either is missing.
    src += "function bz_missing(bz_id, bz_why, bz_resolving) {\n"
           "    if (typeof bz_id !== \"string\") throw new TypeError(\"The \\\"id\\\" argument of "
           "require() must be a string\");\n"
           "    const bz_host = globalThis.require;\n"
           "    if (!bz_resolving && typeof bz_host === \"function\" && bz_id[0] !== \".\" && bz_id[0] !== \"/\" && "
           "bz_id[1] !== \":\") {\n"
           "        try { return bz_host(bz_id); } catch (bz_thrown) {\n"
           "            if (!bz_thrown || bz_thrown.code !== \"MODULE_NOT_FOUND\") throw bz_thrown;\n"
           "        }\n"
           "    }\n"
           "    const bz_error = new Error(\"Cannot find module '\" + bz_id + \"' from \" + " +
           file + " + (bz_why ? \": \" + bz_why : \"\"));\n"
           "    bz_error.code = \"MODULE_NOT_FOUND\";\n"
           "    throw bz_error;\n"
           "}\n";

    if (info.published) {
        src += "function bz_require() { return __bronze_module_lookup(" + file +
               ")[\"default\"]; }\n";
        return src;
    }

    src += "function bz_require() {\n"
           "    if (bz_module) return bz_module.exports;\n"
           "    const bz_self = { exports: {}, id: " + file + ", filename: " + file + ", path: " +
           jsStringLiteral(directoryOf(path)) +
           ", loaded: false, children: [], paths: [], require: require };\n"
           "    bz_module = bz_self;\n"
           "    require.resolve = bz_resolve;\n"
           "    require.cache = {};\n"
           "    require.main = " + std::string(main ? "bz_self" : "undefined") + ";\n"
           "    let bz_done = false;\n"
           "    try {\n"
           "        (function (exports, module, __filename, __dirname) {\n";
    return src;
}

std::string wrapperTail(const std::string& path) {
    return "\n}).call(bz_self.exports, bz_self.exports, bz_self, " + jsStringLiteral(path) + ", " +
           jsStringLiteral(directoryOf(path)) +
           ");\n"
           "        bz_done = true;\n"
           "    } finally {\n"
           "        if (!bz_done) bz_module = undefined;\n"
           "    }\n"
           "    bz_self.loaded = true;\n"
           "    return bz_self.exports;\n"
           "}\n";
}

// The names a file exports, those it passes on from other CommonJS files
// included.
void collectNames(const Graph& graph, uint16_t id, std::set<uint16_t>& visited,
                  std::vector<std::string>& out) {
    if (!visited.insert(id).second) return;
    const ModuleFile& file = *graph.modules[id];
    if (!file.commonjs) {
        for (const auto* exp : file.exports) {
            for (const auto& spec : exp->specifiers) out.push_back(spec.exported);
        }
        return;
    }
    if (file.commonjs->data) return;
    out.insert(out.end(), file.commonjs->names.begin(), file.commonjs->names.end());
    for (const std::string& s : file.commonjs->reexports) {
        const auto target = file.commonjs->targets.find(s);
        if (target != file.commonjs->targets.end() && target->second.found) {
            collectNames(graph, target->second.module, visited, out);
        }
    }
}

struct Wanted {
    // A name asked for by JavaScript, where asking for a missing one is an
    // error; TypeScript may be asking for a type.
    bool required = false;
};

struct Asked {
    bool evaluated = false;
    std::map<std::string, Wanted> names;
};

bool finishOne(Graph& graph, ModuleFile& file, const Asked& asked, DiagnosticSink& diags) {
    CommonJsFile& info = *file.commonjs;
    std::string src;
    auto exports = std::make_unique<ast::ExportNamesDecl>();
    exports->span.file = file.id;
    const auto addExport = [&](const std::string& local, const std::string& exported) {
        ast::ExportSpecifier spec;
        spec.local = local;
        spec.exported = exported;
        spec.span.file = file.id;
        exports->specifiers.push_back(std::move(spec));
    };

    src += "const bz_exports = bz_require();\n";
    addExport("*exports*", "default");
    if (!info.data) {
        addExport("*exports*", "module.exports");
        src += "const bz_object = Object(bz_exports);\n";
        std::vector<std::string> detected;
        std::set<uint16_t> visited;
        collectNames(graph, file.id, visited, detected);
        std::set<std::string> seen{"default", "module.exports"};
        size_t slot = 0;
        const auto addName = [&](const std::string& name, bool required) {
            if (!seen.insert(name).second) return;
            const std::string local = "x" + std::to_string(slot++);
            const std::string literal = jsStringLiteral(name);
            const std::string read = "bz_object[" + literal + "]";
            src += "const bz_" + local + " = ";
            src += required ? literal + " in bz_object ? " + read + " : bz_absent(" + literal + ")"
                            : read;
            src += ";\n";
            addExport("*" + local + "*", name);
        };
        for (const std::string& name : detected) addName(name, false);
        bool absent = false;
        for (const auto& [name, wanted] : asked.names) {
            absent = absent || (wanted.required && !seen.count(name));
            addName(name, wanted.required);
        }
        if (absent) {
            src += "function bz_absent(bz_name) { throw new SyntaxError(\"The CommonJS module \" + " +
                   jsStringLiteral(file.displayName) +
                   " + \" has no export named '\" + bz_name + \"'\"); }\n";
        }
    }

    SyntheticTokens synthetic = lexSynthetic(src, file.id, diags);
    if (diags.hasErrors()) return false;
    std::vector<Token> tokens = std::move(synthetic.tokens);
    Token end{};
    end.kind = TokenKind::EndOfFile;
    end.span.file = file.id;
    tokens.push_back(end);
    auto parsed = Parser(std::move(tokens), diags, file.id).parseModule("<commonjs>");
    if (!parsed) {
        diags.error(Span{}, "internal error: the exports of " + file.displayName + " did not parse");
        return false;
    }
    for (auto& stmt : parsed->body) file.ast->body.push_back(std::move(stmt));
    file.exports.push_back(exports.get());
    file.ast->body.push_back(std::move(exports));
    info.evaluated = true;
    return true;
}

}  // namespace

std::string jsStringLiteral(std::string_view text) {
    std::string out = "\"";
    for (size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c < 0x20) {
            appendHexEscape(out, c);
        } else {
            out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

SyntheticTokens lexSynthetic(const std::string& source, uint16_t fileId, DiagnosticSink& diags) {
    SyntheticTokens out;
    out.buffer = std::make_unique<SourceBuffer>("<commonjs>", source, fileId);
    out.names = std::make_unique<std::deque<std::string>>();
    out.tokens = Lexer(*out.buffer, diags).lex();
    if (!out.tokens.empty() && out.tokens.back().kind == TokenKind::EndOfFile) {
        out.tokens.pop_back();
    }
    std::map<std::string_view, std::string_view> renamed;
    for (Token& t : out.tokens) {
        t.span.begin = 0;
        t.span.end = 0;
        if (t.kind != TokenKind::Identifier || t.text.substr(0, 3) != "bz_") continue;
        auto known = renamed.find(t.text);
        if (known == renamed.end()) {
            out.names->push_back("*" + std::string(t.text.substr(3)) + "*");
            known = renamed.emplace(t.text, out.names->back()).first;
        }
        t.text = known->second;
    }
    return out;
}

std::vector<Token> wrapCommonJs(std::vector<Token> file, const CommonJsFile& info,
                                const std::string& path, uint16_t fileId, bool main,
                                std::vector<SyntheticTokens>& keep, DiagnosticSink& diags) {
    Token end{};
    end.kind = TokenKind::EndOfFile;
    end.span.file = fileId;
    if (!file.empty() && file.back().kind == TokenKind::EndOfFile) {
        end = file.back();
        file.pop_back();
    }
    // The two halves are only a program together, but each is a token
    // sequence on its own; nothing in the lexer spans them.
    SyntheticTokens head = lexSynthetic(wrapperHead(info, path, main), fileId, diags);
    std::vector<Token> out = std::move(head.tokens);
    keep.push_back(std::move(head));
    if (!info.published) {
        out.insert(out.end(), file.begin(), file.end());
        SyntheticTokens tail = lexSynthetic(wrapperTail(path), fileId, diags);
        // Errors at the end of the file (an unclosed brace) point there.
        for (Token& t : tail.tokens) t.span = end.span;
        out.insert(out.end(), tail.tokens.begin(), tail.tokens.end());
        keep.push_back(std::move(tail));
    }
    out.push_back(end);
    return out;
}

std::string dataModuleSource(DataKind kind, std::string_view text) {
    if (kind != DataKind::Bytes && text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
    if (kind == DataKind::Json) return "module.exports = JSON.parse(" + jsStringLiteral(text) + ");";
    if (kind == DataKind::Text) return "module.exports = " + jsStringLiteral(text) + ";";
    std::string literal = "\"";
    for (const char c : text) appendHexEscape(literal, static_cast<unsigned char>(c));
    literal += '"';
    return "const text = " + literal +
           ", bytes = new Uint8Array(text.length);\n"
           "for (let i = 0; i < text.length; i++) bytes[i] = text.charCodeAt(i);\n"
           "module.exports = bytes;";
}

bool finishCommonJs(Graph& graph, DiagnosticSink& diags) {
    std::map<uint16_t, Asked> asked;
    const auto target = [&](const ModuleFile& file, const std::string& edge) -> ModuleFile* {
        const auto dep = file.deps.find(edge);
        if (dep == file.deps.end()) return nullptr;
        ModuleFile* found = graph.modules[dep->second].get();
        return found && found->commonjs ? found : nullptr;
    };
    for (const uint16_t id : graph.evaluationOrder) {
        const ModuleFile& file = *graph.modules[id];
        if (id == 0 && file.commonjs) asked[id].evaluated = true;
        // Every edge of `deps` is an import; a require is in `targets`.
        for (const auto& dep : file.deps) {
            if (graph.modules[dep.second]->commonjs) asked[dep.second].evaluated = true;
        }
        const bool typescript = Parser::isTypeScriptPath(file.displayName);
        const auto want = [&](ModuleFile* to, const std::string& name, Span span) {
            if (name == "default" || name == "module.exports") return true;
            if (to->commonjs->data) {
                if (typescript) return true;
                diags.error(span, "module " + to->displayName + " has only a default export, not '" +
                                      name + "': import the value and read it from there");
                return false;
            }
            Wanted& wanted = asked[to->id].names[name];
            wanted.required = wanted.required || !(typescript || to->commonjs->empty);
            return true;
        };
        for (const auto* imp : file.imports) {
            ModuleFile* to = target(file, edgeKey(*imp));
            if (!to) continue;
            for (const auto& spec : imp->specifiers) {
                if (!spec.isNamespace && !want(to, spec.imported, spec.span)) return false;
            }
        }
        for (const auto* exp : file.exports) {
            ModuleFile* to =
                exp->hasFrom ? target(file, edgeKey(exp->fromSpecifier, exp->attributeType)) : nullptr;
            if (!to) continue;
            for (const auto& spec : exp->specifiers) {
                if (!want(to, spec.local, spec.span)) return false;
            }
        }
    }
    for (const auto& [id, what] : asked) {
        if (what.evaluated && !finishOne(graph, *graph.modules[id], what, diags)) return false;
    }
    return true;
}

}  // namespace bronze::modules
