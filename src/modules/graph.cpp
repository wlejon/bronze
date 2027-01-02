// Reading the graph: one file at a time, each parsed exactly once, following
// specifiers depth-first in source order. What comes out is a post-order —
// dependencies before dependents, entry last — which is the ES evaluation
// order, and which stays the answer inside a cycle: 16.2.1.5.3 evaluates each
// member once, on the way out of the walk.

#include <algorithm>
#include <fstream>
#include <sstream>

#include "ast/query_walk.h"
#include "ast/ast.h"
#include "modules/commonjs.h"
#include "modules/decorator_runtime.h"
#include "modules/file_reader.h"
#include "modules/graph.h"
#include "modules/instrument.h"
#include "modules/modules.h"
#include "modules/resolve.h"
#include "modules/wasm_file.h"
#include "parse/parser.h"
#include "parse/with_scope.h"

namespace bronze::modules {

namespace {

// `import(`./text/${language}.json`, { with: { type: "json" } })`.
bool isJsonTail(const std::string& tail) {
    return tail.size() >= 5 && tail.compare(tail.size() - 5, 5, ".json") == 0;
}

}  // namespace

// What makes a template-literal specifier globbable. The head is everything
// before the FIRST interpolation and the tail everything after it — later
// quasis and later interpolations are folded into the tail's refusal below,
// because a second `${}` is a second wildcard and one glob cannot say where the
// first ends.
//
// Three rules, all about reach rather than taste: the head must contain a `/`,
// so the pattern names a directory it can enumerate; the tail may not, which
// together with the head's last `/` pins the interpolation inside a single
// FILENAME; and the tail must end in a module extension, so that filename is
// a module's and the interpolation is its STEM. `${x}` filling in
// `../../etc/passwd` therefore matches nothing — it would have to be the name
// of a file in that one directory. Without the third rule `../../${x}` is a
// glob over everything in a directory — a `.gitignore` included — for an
// interpolation that may well carry a path of its own; that pattern is not a
// bounded set of files, and refusing it here is what routes the call to the
// runtime instead (loadDependencies warns at the site). Backslashes are
// refused outright on both sides: a specifier is a URL path, and the one place
// a `\` could appear is a Windows path that leaked in.
bool dynamicImportPattern(const ast::TemplateLit& tpl, std::string& head, std::string& tail) {
    if (tpl.exprs.size() != 1 || tpl.quasis.size() != 2) return false;
    head = tpl.quasis[0];
    tail = tpl.quasis[1];
    if (head.find('/') == std::string::npos) return false;
    if (head.find('\\') != std::string::npos) return false;
    if (tail.find('/') != std::string::npos || tail.find('\\') != std::string::npos) return false;
    return isModuleFileName(tail) || isJsonTail(tail);
}

// What the loader says at a dynamic `import()` it will not follow. The text
// names the shape it saw, because the fix differs: a template can be made
// globbable by ending it in a module extension, an identifier cannot.
std::string unfollowedImportMessage(const ast::Expr& specifier) {
    std::string what;
    if (const auto* t = ast::exactAs<const ast::TemplateLit*>(&specifier)) {
        std::string text;
        for (size_t i = 0; i < t->quasis.size(); ++i) {
            if (i > 0) text += "${...}";
            text += t->quasis[i];
        }
        what = "dynamic import() of `" + text + "` is not followed at compile time";
        if (t->exprs.size() == 1 && t->quasis.size() == 2 &&
            t->quasis[0].find('/') != std::string::npos && !isModuleFileName(t->quasis[1])) {
            what += ": the text after the interpolation does not end in a module extension "
                    "(.js, .mjs, .cjs, .jsx, .ts, .mts, .cts, .tsx), so the pattern names no "
                    "bounded set of files";
        } else {
            what += ": only a template with one interpolation, a head naming a directory "
                    "and a tail ending in a module extension can be globbed";
        }
    } else {
        what = "dynamic import() with a non-constant specifier is not followed at compile time";
    }
    return what + "; no module joins the graph for it, and at run time the call is answered "
                  "by the host's dynamic-import hook or rejected with \"Cannot resolve module\"";
}

namespace {

bool readFile(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}



// The depth-first walk. Meeting an id that is already known is the same answer
// whether it is a diamond or a cycle: the module is loaded, and the edge needs
// nothing from this walk but its id. What separates the two is the POST-order
// the walk records — a diamond's target has already been appended to the
// evaluation order, a cycle's has not and will be appended when its own load
// finishes, which is 16.2.1.5.3's "a module in a cycle is evaluated once, on
// the way out".
//
// The finder is the whole-tree walk every free-name query uses
// (`ast::detail::IdentVisitor`), with its name bookkeeping switched off: an
// `import()` can stand anywhere an expression can — a parameter default, a
// class field, a destructuring default or member target — and a walk of its
// own had already missed several of those places.
class DynamicImportFinder : public ast::detail::IdentVisitor {
public:
    struct Written {
        std::string specifier;
        Span span;
        std::string attributeType;
    };
    std::vector<Written> list;
    // Template-literal specifiers, head and tail, in source order.
    std::vector<DynamicImportPattern> patterns;
    // The calls neither list above will answer — a non-constant specifier
    // the graph cannot follow — with the warning each one earns.
    std::vector<std::pair<std::string, Span>> unfollowed;

    void scan(const ast::Node* n) {
        if (n) n->accept(*this);
    }

    void mention(const std::string&) override {}
    using IdentVisitor::visit;
    void visit(const ast::DynamicImportExpr& di) override {
        const auto* s = ast::exactAs<const ast::StringLit*>(di.specifier.get());
        if (di.options && di.attributeType.empty()) {
            unfollowed.emplace_back("import() whose options are not a literal '{ with: { type: \"...\" } }' is not followed "
                                    "at compile time", di.span);
        } else if (s) {
            list.push_back({s->value, di.span, di.attributeType});
        } else {
            DynamicImportPattern p;
            const auto* t = ast::exactAs<const ast::TemplateLit*>(di.specifier.get());
            // Without its attribute a JSON import is an error, but only where
            // a file is named; the pattern is the runtime's then.
            if (t && dynamicImportPattern(*t, p.head, p.tail) &&
                !(isJsonTail(p.tail) && di.attributeType.empty())) {
                p.span = di.span;
                p.attributeType = di.attributeType;
                patterns.push_back(std::move(p));
            } else if (di.specifier) {
                unfollowed.emplace_back(unfollowedImportMessage(*di.specifier), di.span);
            }
        }
        scan(di.specifier.get());
        scan(di.options.get());
    }
};

bool hasImportOrExport(const ast::Module& mod) {
    for (const auto& stmt : mod.body) {
        if (ast::exactAs<const ast::ImportDecl*>(stmt.get())) return true;
        if (ast::exactAs<const ast::ExportNamesDecl*>(stmt.get())) return true;
    }
    return false;
}

// `importsAtRun`: an `import()` makes nothing a module.
bool hasModuleDeclaration(const ast::Module& mod, bool importsAtRun) {
    if (hasImportOrExport(mod)) return true;
    if (importsAtRun) return false;
    DynamicImportFinder finder;
    for (const auto& stmt : mod.body) {
        finder.scan(stmt.get());
    }
    return !finder.list.empty() || !finder.patterns.empty();
}

class Loader {
public:
    Loader(SourceSet& sources, DiagnosticSink& diags, Graph& graph, const ModuleOptions& options)
        : sources_(sources), diags_(diags), graph_(graph), options_(options), reader_(options) {}

    bool load(const std::filesystem::path& path, Span importSpan, uint16_t& outId,
              Arrival arrival = Arrival::Entry) {
        const std::string key = path.generic_string();
        auto known = byPath_.find(key);
        if (known != byPath_.end()) {
            // One module, parsed once, evaluated once — which is what "a file
            // imported twice is instantiated once" means, and it is also all a
            // cycle needs: following the back edge again would not read a
            // second copy of anything.
            outId = known->second;
            return true;
        }

        if (options_.accessCheck) {
            const std::string refused = options_.accessCheck(path);
            if (!refused.empty()) {
                sources_.add(path.generic_string(), "");
                diags_.error(importSpan, refused);
                return false;
            }
        }

        if (options_.customLoader) {
            CustomModuleResult custom = options_.customLoader(path);
            if (custom.handled) {
                if (!custom.error.empty()) {
                    sources_.add(path.generic_string(), "");
                    diags_.error(importSpan, custom.error);
                    return false;
                }
                const SourceBuffer& buffer = sources_.add(path.generic_string(), custom.jsSource);
                if (options_.dependencyLog) {
                    options_.dependencyLog->usedCustomLoader = true;
                    for (const std::string& extra : custom.extraFilesRead) {
                        options_.dependencyLog->filesRead.push_back(extra);
                    }
                }
                return loadBuffer(path, buffer, importSpan, outId, Arrival::Generated);
            }
        }

        std::string text;
        const bool read = readFile(path, text);
        if (read && isWasmFile(path)) {
            arrival = Arrival::Generated;
            std::string source;
            if (!wasmFileSource(text, path.generic_string(), importSpan, diags_, source)) {
                sources_.add(path.generic_string(), "");
                return false;
            }
            text = std::move(source);
        }
        const SourceBuffer& buffer = sources_.add(path.generic_string(), read ? text : "");
        if (read && options_.dependencyLog) options_.dependencyLog->filesRead.push_back(path.generic_string());
        if (!read) {
            diags_.error(importSpan, "cannot read module " + path.generic_string());
            return false;
        }
        return loadBuffer(path, buffer, importSpan, outId, arrival);
    }

    // A JSON, text or bytes file, as a CommonJS module whose body is its value.
    // One file asked for in two ways is two modules; `?` ends no file's name,
    // so the second's key is no path.
    bool loadData(const std::filesystem::path& path, DataKind kind, Span importSpan, uint16_t& outId) {
        std::string key = path.generic_string();
        if (kind == DataKind::Text) key += "?text";
        if (kind == DataKind::Bytes) key += "?bytes";
        auto known = byPath_.find(key);
        if (known != byPath_.end()) {
            outId = known->second;
            return true;
        }
        const std::string refused = options_.accessCheck ? options_.accessCheck(path) : std::string();
        std::string text;
        if (!refused.empty() || !readFile(path, text)) {
            sources_.add(path.generic_string(), "");
            diags_.error(importSpan,
                         refused.empty() ? "cannot read module " + path.generic_string() : refused);
            return false;
        }
        const SourceBuffer& buffer = sources_.add(path.generic_string(), std::move(text));
        if (options_.dependencyLog) options_.dependencyLog->filesRead.push_back(path.generic_string());
        if (!hasRoomForFile(importSpan)) return false;
        std::string body;
        if (!dataModuleBody(kind, path.string(), buffer.text(), importSpan, diags_, body)) return false;

        auto file = std::make_unique<ModuleFile>();
        file->id = buffer.fileId();
        file->path = path;
        file->displayName = key;
        file->commonjs = std::make_unique<CommonJsFile>();
        file->commonjs->data = true;
        file->commonjs->published = isPublished(key);
        std::vector<SyntheticTokens> keep;
        keep.push_back(lexSynthetic(body, file->id, diags_));
        if (!parseCommonJs(*file, std::vector<Token>(keep[0].tokens), {}, buffer, keep)) return false;
        return addFile(std::move(file), key, outId);
    }

    // A module no file holds. What a package's `browser` map leaves out is one
    // for the program, whose exports are an empty object; a host's module is
    // what the host's `require` gives.
    static bool isFileless(const std::filesystem::path& path) {
        return isEmptyModule(path) || !hostModuleName(path).empty();
    }
    bool loadFileless(const std::filesystem::path& path, Span importSpan, uint16_t& outId) {
        const std::string key = path.generic_string();
        const std::string host = hostModuleName(path);
        auto known = byPath_.find(key);
        if (known != byPath_.end()) {
            outId = known->second;
            return true;
        }
        if (!hasRoomForFile(importSpan)) return false;
        const SourceBuffer& buffer = sources_.add(key, "");
        auto file = std::make_unique<ModuleFile>();
        file->id = buffer.fileId();
        file->path = key;
        file->displayName = key;
        file->commonjs = std::make_unique<CommonJsFile>();
        file->commonjs->empty = host.empty();
        file->commonjs->published = isPublished(key);
        std::vector<SyntheticTokens> keep;
        std::vector<Token> tokens;
        if (!host.empty() && !file->commonjs->published) {
            file->commonjs->specifiers.push_back(host);
            keep.push_back(lexSynthetic("module.exports = require(" + jsStringLiteral(host) + ");", file->id, diags_));
            tokens = keep[0].tokens;
        }
        if (!parseCommonJs(*file, std::move(tokens), {}, buffer, keep)) return false;
        return addFile(std::move(file), key, outId);
    }

    bool loadSource(const std::filesystem::path& path, const std::string& text, Span importSpan, uint16_t& outId,
                    Arrival arrival = Arrival::Entry) {
        const std::string key = path.generic_string();
        auto known = byPath_.find(key);
        if (known != byPath_.end()) {
            outId = known->second;
            return true;
        }

        const SourceBuffer& buffer = sources_.add(path.generic_string(), text);
        return loadBuffer(path, buffer, importSpan, outId, arrival);
    }

    bool loadBuffer(const std::filesystem::path& path, const SourceBuffer& buffer, Span importSpan, uint16_t& outId,
                    Arrival arrival) {
        if (!hasRoomForFile(importSpan)) return false;

        const std::string key = path.generic_string();
        auto file = std::make_unique<ModuleFile>();
        file->id = buffer.fileId();
        file->path = path;
        file->displayName = key;
        // An instance of this file already exists in the realm. Only for a
        // non-entry file: the entry is the program being compiled now, and a
        // driver script run twice must run twice (graph.h states the rule).
        file->isExternal = buffer.fileId() != 0 && isPublished(key);
        file->isRunning = file->isExternal &&
                          std::find(options_.runningModules.begin(), options_.runningModules.end(), key) !=
                              options_.runningModules.end();

        FileReading reading;
        if (!reader_.read(buffer, path, resolvesFrom(*file), arrival, importSpan, diags_, reading)) {
            return false;
        }
        if (reading.commonJs) {
            // What an earlier unit published of such a file is its exports
            // object, which the wrapper reads: nothing else of an external
            // module's treatment fits a file whose names are found at run time.
            file->commonjs = std::make_unique<CommonJsFile>();
            file->commonjs->published = file->isExternal;
            file->isExternal = false;
            std::vector<Token> tokens =
                reading.hasTokens ? std::move(reading.tokens) : reader_.lex(buffer, reading, diags_);
            if (diags_.hasErrors()) return false;
            scanCommonJs(tokens, *file->commonjs);
            if (file->commonjs->published) file->commonjs->specifiers = file->commonjs->reexports;
            std::vector<SyntheticTokens> keep;
            if (!parseCommonJs(*file, std::move(tokens), reading.source, buffer, keep)) return false;
            if (!file->commonjs->published) instrument(*file, buffer);
            return addFile(std::move(file), key, outId);
        }

        // ECMA-262 11.2.2: module code is always strict mode code. Every file
        // but the entry is module code by construction — it was REACHED through
        // a specifier, which is what makes it one — so it is parsed strict
        // without asking. The entry is the only ambiguous file: pointed at a
        // program with no `import` and no `export`, bronze compiles a Script,
        // and 121 pinned single-file cases are sloppy-by-default programs.
        //
        // So the entry is parsed, asked whether it turned out to be a module,
        // and parsed AGAIN when it did. A second parse and not a flag flipped
        // afterwards, because strictness decides EARLY ERRORS — a duplicate
        // parameter name, an octal literal, `delete x` — and those are raised
        // during the parse that has already happened. It costs one extra parse
        // of one file per build.
        auto parse = [&](bool forceStrict, DiagnosticSink& sink, bool scriptGoal = false) {
            // The first parse takes the tokens the reading was decided from.
            std::vector<Token> tokens =
                reading.hasTokens ? std::move(reading.tokens) : reader_.lex(buffer, reading, sink);
            reading.hasTokens = false;
            if (sink.hasErrors()) return std::unique_ptr<ast::Module>();
            Parser parser(std::move(tokens), sink, file->id);
            parser.setSourceOptions(reading.source, &buffer).setKeepsOpenNames(options_.debugScripts != nullptr);
            parser.setScriptGoal(scriptGoal);
            if (file->id == 0) {
                parser.setClassicScript(options_.classicScript).setClassicScriptMarker(options_.classicScriptMarker);
                parser.setEvalCode(options_.evalCode);
            }
            return parser.parseModule(file->displayName, forceStrict);
        };

        const bool nonEntryFile = buffer.fileId() != 0;
        if (nonEntryFile) {
            file->ast = parse(/*forceStrict=*/true, diags_);
            if (!file->ast || diags_.hasErrors()) return false;
        } else {
            DiagnosticSink sloppySink;
            file->ast = parse(/*forceStrict=*/false, sloppySink);
            if (file->ast && !sloppySink.hasErrors()) {
                if (!file->ast->strict && hasModuleDeclaration(*file->ast, options_.importsAtRun)) {
                    // `import()` alone links as a module does, and a script
                    // may write it.
                    const bool scriptGoal = !hasImportOrExport(*file->ast);
                    file->ast = parse(/*forceStrict=*/true, diags_, scriptGoal);
                    if (!file->ast || diags_.hasErrors()) return false;
                } else {
                    for (const auto& d : sloppySink.all()) {
                        if (d.severity == Severity::Error) diags_.error(d.span, d.message);
                        else if (d.severity == Severity::Warning) diags_.warning(d.span, d.message);
                    }
                }
            } else {
                // An entry file that fails its sloppy parse is retried strict
                // into a scratch sink before reporting: a module whose
                // strictness matters to an early error must be parsed in module mode.
                // What `eval` is given is no module, and its error is one.
                DiagnosticSink strictSink;
                auto strictAst = options_.evalCode ? nullptr : parse(/*forceStrict=*/true, strictSink);
                if (strictAst && !strictSink.hasErrors()) {
                    file->ast = std::move(strictAst);
                } else {
                    const auto& reportSink = strictSink.hasErrors() ? strictSink : sloppySink;
                    for (const auto& d : reportSink.all()) {
                        if (d.severity == Severity::Error) diags_.error(d.span, d.message);
                        else if (d.severity == Severity::Warning) diags_.warning(d.span, d.message);
                    }
                    return false;
                }
            }
        }

        // Text no file holds has no source to show, and an external module's
        // code is the unit's that ran it.
        if (arrival != Arrival::Generated && !file->isExternal) instrument(*file, buffer);
        return addFile(std::move(file), key, outId);
    }

private:
    static constexpr size_t kMaxModules = 4000;

    void instrument(ModuleFile& file, const SourceBuffer& buffer) {
        if (!options_.debugScripts) return;
        InstrumentOptions how;
        how.commonJs = file.commonjs != nullptr;
        how.isModule = file.id != 0 || hasModuleDeclaration(*file.ast, options_.importsAtRun);
        if (file.id == 0) how.classicScriptMarker = options_.classicScriptMarker;
        instrumentForDebugging(*file.ast, buffer, file.displayName, how, options_.debugScripts);
    }

    bool hasRoomForFile(Span importSpan) {
        if (sources_.size() <= kMaxModules) return true;
        diags_.error(importSpan, "module graph exceeds " + std::to_string(kMaxModules) +
                                     " files; bronze numbers files in 16 bits");
        return false;
    }

    // Whether an earlier unit of the realm left an instance under `key`.
    bool isPublished(const std::string& key) const {
        return std::find(options_.externalModules.begin(), options_.externalModules.end(), key) !=
               options_.externalModules.end();
    }

    // Parses a CommonJS file inside its wrapper: sloppy unless it says
    // otherwise, since it is function code rather than module code. The wrapper
    // itself is a file of a module graph like any other, which is strict.
    bool parseCommonJs(ModuleFile& file, std::vector<Token> tokens, const SourceOptions& source,
                       const SourceBuffer& buffer, std::vector<SyntheticTokens>& keep) {
        if (diags_.hasErrors()) return false;
        tokens = wrapCommonJs(std::move(tokens), *file.commonjs, file.displayName, file.id,
                              file.id == 0, keep, diags_);
        if (diags_.hasErrors()) return false;
        Parser parser(std::move(tokens), diags_, file.id);
        parser.setSourceOptions(source, &buffer).setKeepsOpenNames(options_.debugScripts != nullptr);
        file.ast = parser.parseModule(file.displayName);
        if (!file.ast || diags_.hasErrors()) return false;
        file.ast->strict = true;
        return true;
    }

    bool addFile(std::unique_ptr<ModuleFile> file, const std::string& key, uint16_t& outId) {
        // Left open by the parser while the debugger's calls were written in.
        if (file->ast->hasOpenNames) {
            with_scope::resolveNames(*file->ast, file->id, diags_);
            if (diags_.hasErrors()) return false;
        }
        for (const auto& stmt : file->ast->body) {
            if (const auto* imp = ast::exactAs<const ast::ImportDecl*>(stmt.get())) {
                file->imports.push_back(imp);
            } else if (const auto* exp = ast::exactAs<const ast::ExportNamesDecl*>(stmt.get())) {
                file->exports.push_back(exp);
            }
        }

        const uint16_t id = file->id;
        // Registered BEFORE its dependencies are followed, which is the whole
        // of cycle support: a specifier that comes back round to this file
        // finds it here and stops.
        byPath_[key] = id;
        if (graph_.modules.size() <= id) graph_.modules.resize(id + 1);
        graph_.modules[id] = std::move(file);

        if (!loadDependencies(*graph_.modules[id])) return false;

        graph_.evaluationOrder.push_back(id);
        outId = id;
        return true;
    }

    bool loadDependencies(ModuleFile& file) {
        // The imports and the `export ... from`s, in source order together
        // (16.2.1.3 ModuleRequests): a re-export evaluates its target exactly
        // as an import does.
        auto followExportsUpTo = [&, next = size_t{0}](uint32_t end) mutable {
            for (; next < file.exports.size(); ++next) {
                const auto* exp = file.exports[next];
                if (!exp->hasFrom) continue;
                if (exp->fromSpan.begin > end) return true;
                if (!follow(file, exp->fromSpecifier, exp->fromSpan, exp->attributeType)) return false;
            }
            return true;
        };
        for (const auto* imp : file.imports) {
            if (!followExportsUpTo(imp->specifierSpan.begin)) return false;
            if (!follow(file, imp->specifier, imp->specifierSpan, imp->attributeType, edgeKey(*imp),
                        imp->isRequire ? RequestKind::Require : RequestKind::Import)) {
                return false;
            }
        }
        if (!followExportsUpTo(UINT32_MAX)) return false;
        if (file.commonjs) {
            for (const std::string& specifier : file.commonjs->specifiers) {
                if (!followRequire(file, specifier)) return false;
            }
        }
        DynamicImportFinder finder;
        for (const auto& stmt : file.ast->body) {
            finder.scan(stmt.get());
        }
        if (options_.importsAtRun) {
            graph_.importsAtRun |= !finder.list.empty() || !finder.patterns.empty() || !finder.unfollowed.empty();
            return true;
        }
        for (const auto& item : finder.list) {
            if (!follow(file, item.specifier, item.span, item.attributeType)) return false;
        }
        for (auto& pattern : finder.patterns) {
            if (!followPattern(file, pattern)) return false;
        }
        // A warning and not an error: the program is complete without these
        // modules, exactly as it is on the web until the string arrives. What
        // the author needs to know is that nothing was compiled for the call.
        for (const auto& item : finder.unfollowed) {
            diags_.warning(item.second, item.first);
        }
        return true;
    }

    // Glob one template-literal specifier and follow every file it matches.
    //
    // The directory is the head's, resolved against the importer exactly as a
    // written specifier would be — so an import map or a module root that
    // redirects the head redirects the whole pattern. A pattern that matches
    // nothing is not an error: the program may simply never take that path, and
    // a compile-time failure would be a stricter rule than the web's, where the
    // string is not even looked at until it is used.
    bool followPattern(ModuleFile& file, DynamicImportPattern& pattern) {
        const size_t slash = pattern.head.find_last_of('/');
        if (slash == std::string::npos) return true;  // no directory to enumerate
        const std::string dirSpec = pattern.head.substr(0, slash + 1);
        const std::string namePrefix = pattern.head.substr(slash + 1);

        std::filesystem::path dir;
        // A directory the host refuses to let the program read is listed as
        // one that is not there: its pattern matches nothing.
        const bool haveDir = resolveSpecifierDirectory(dirSpec, resolvesFrom(file), options_.moduleRoots, dir) &&
                             !(options_.accessCheck && !options_.accessCheck(dir).empty());
        const std::vector<std::string> names =
            haveDir ? listGlobMatches(dir, namePrefix, pattern.tail) : std::vector<std::string>{};
        if (options_.dependencyLog) {
            options_.dependencyLog->globs.push_back(
                {dirSpec, resolvesFrom(file).generic_string(), namePrefix, pattern.tail, names});
        }
        if (!haveDir) {
            // No such directory is the same answer as an empty one: the
            // pattern still gets its (empty) table, so every string the call
            // computes is a MISS in it — named in the rejection — rather than
            // a call the runtime, and a host hook, would be asked to answer.
            // The set was bounded at compile time; nothing on disk later can
            // widen it.
            file.dynPatterns.push_back(std::move(pattern));
            return true;
        }

        for (const std::string& name : names) {
            const std::string specifier = dirSpec + name;
            if (!follow(file, specifier, pattern.span, pattern.attributeType)) return false;
            pattern.specifiers.push_back(specifier);
        }
        file.dynPatterns.push_back(std::move(pattern));
        return true;
    }

public:
    // After the load: the file every type-only specifier names, so that the
    // linker can read its type exports. A file the graph holds anyway is that
    // module; one no value edge reached (`import type { T } from './types'`
    // of a file that declares only types) is read for its types alone into
    // `Graph::typeModules`, and so are the files its own imports and
    // re-exports name, since its exports may be re-exports. Everything here
    // goes to a scratch sink: a type-only specifier that resolves to nothing,
    // or a file that does not parse, is not an error — node never looks at
    // either — and the name it would have bound only hints nothing.
    void resolveTypeSpecifiers() {
        auto want = [&](ModuleFile& file, const std::string& specifier) {
            if (specifier.empty() || file.deps.count(specifier) || file.typeDeps.count(specifier)) {
                return;
            }
            DiagnosticSink scratch;
            std::filesystem::path target;
            const ProjectConfig* config = nullptr;
            if (!reader_.configure(resolvesFrom(file), Span{}, scratch, config)) return;
            if (!resolveSpecifier(
                    reader_.request(specifier, resolvesFrom(file), RequestKind::Import, config),
                    options_.moduleRoots, Span{}, scratch, target)) {
                return;
            }
            const std::string key = target.generic_string();
            auto known = byPath_.find(key);
            if (known == byPath_.end()) {
                uint16_t id = 0;
                if (!loadForTypes(target, id)) return;
                known = byPath_.find(key);
            }
            file.typeDeps[specifier] = known->second;
        };
        auto wantAll = [&](ModuleFile& file, bool typeOnly) {
            if (!file.ast) return;
            for (const auto& imp : file.ast->typeImports) want(file, imp.specifier);
            for (const auto& exp : file.ast->typeExports) {
                if (exp.hasFrom) want(file, exp.fromSpecifier);
            }
            if (!typeOnly) return;
            for (const auto* imp : file.imports) want(file, imp->specifier);
            for (const auto* exp : file.exports) {
                if (exp->hasFrom) want(file, exp->fromSpecifier);
            }
        };
        for (auto& file : graph_.modules) {
            if (file) wantAll(*file, false);
        }
        // Index, not iterator: reading a file for its types may append more.
        for (size_t i = 0; i < graph_.typeModules.size(); ++i) wantAll(*graph_.typeModules[i], true);
    }

private:
    // Read and parse a file for the types it declares. It gets no source id:
    // nothing in it is compiled, and no diagnostic ever points into it (a
    // contradicted annotation is reported where the annotation is written).
    bool loadForTypes(const std::filesystem::path& path, uint16_t& outId) {
        const size_t id = graph_.modules.size() + graph_.typeModules.size();
        if (graph_.typeModules.size() >= kMaxModules || id >= UINT16_MAX) return false;
        if (options_.accessCheck && !options_.accessCheck(path).empty()) return false;
        std::string text;
        if (isWasmFile(path) || path.extension() == ".json" || !readFile(path, text)) return false;
        if (options_.dependencyLog) options_.dependencyLog->typeFilesRead.push_back(path.generic_string());
        auto file = std::make_unique<ModuleFile>();
        file->id = static_cast<uint16_t>(id);
        file->path = path;
        file->displayName = path.generic_string();
        file->typeSource = std::make_unique<SourceBuffer>(file->displayName, std::move(text));
        DiagnosticSink scratch;
        FileReading reading;
        if (!reader_.read(*file->typeSource, path, path, Arrival::Import, Span{}, scratch, reading) ||
            !reading.hasTokens || reading.commonJs) {
            return false;
        }
        Parser parser(std::move(reading.tokens), scratch);
        parser.setSourceOptions(reading.source, file->typeSource.get());
        file->ast = parser.parseModule(file->displayName, true);
        if (!file->ast || scratch.hasErrors()) return false;
        for (const auto& stmt : file->ast->body) {
            if (const auto* imp = ast::exactAs<const ast::ImportDecl*>(stmt.get())) {
                file->imports.push_back(imp);
            } else if (const auto* exp = ast::exactAs<const ast::ExportNamesDecl*>(stmt.get())) {
                file->exports.push_back(exp);
            }
        }
        byPath_[file->displayName] = file->id;
        outId = file->id;
        graph_.typeModules.push_back(std::move(file));
        return true;
    }

    // The path a file's specifiers resolve from: its own, except for an entry
    // the host says lives elsewhere (see `ModuleOptions::entryResolvesAs`).
    const std::filesystem::path& resolvesFrom(const ModuleFile& file) const {
        if (file.id == 0 && !options_.entryResolvesAs.empty()) return options_.entryResolvesAs;
        return file.path;
    }

    // Records a resolution that searched. An import joined to its importer's
    // directory and found there could land nowhere else.
    void logEdge(const Request& request, const std::filesystem::path& target) {
        if (!options_.dependencyLog) return;
        const std::string& s = request.specifier;
        if (request.kind == RequestKind::Import && (s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0)) {
            std::error_code ec;
            const std::filesystem::path joined =
                std::filesystem::weakly_canonical(request.importer.parent_path() / s, ec);
            if (!ec && joined == target) return;
        }
        options_.dependencyLog->edges.push_back({s, request.importer.generic_string(),
                                                 target.generic_string(),
                                                 request.kind == RequestKind::Require, request.anyFile});
    }

    bool follow(ModuleFile& file, const std::string& specifier, Span span,
                const std::string& attributeType) {
        return follow(file, specifier, span, attributeType, edgeKey(specifier, attributeType),
                      RequestKind::Import);
    }

    bool follow(ModuleFile& file, const std::string& specifier, Span span,
                const std::string& attributeType, const std::string& edge, RequestKind how) {
        if (file.deps.count(edge)) return true;  // the same import twice is one edge

        uint16_t targetId = 0;
        if (specifier == kDecoratorRuntimeSpecifier) {
            if (!loadSource(specifier, std::string(decoratorRuntimeSource()), span, targetId,
                            Arrival::Generated)) {
                return false;
            }
            file.deps[edge] = targetId;
            return true;
        }

        DataKind kind = DataKind::Json;
        const bool attributed = !attributeType.empty();
        if (attributed && !dataKindOfType(attributeType, kind)) {
            diags_.error(span, "\"" + specifier + "\" is imported with type \"" + attributeType +
                                   "\", which bronze does not read; it reads json, text and bytes");
            return false;
        }
        const ProjectConfig* config = nullptr;
        if (!reader_.configure(resolvesFrom(file), span, diags_, config)) return false;
        Request request = reader_.request(specifier, resolvesFrom(file), how, config);
        request.anyFile = attributed;
        std::filesystem::path target;
        if (!resolveSpecifier(request, options_.moduleRoots, span, diags_, target)) return false;
        logEdge(request, target);
        const bool json = !attributed && isJsonModule(target);
        if (json && how == RequestKind::Import && !(config && config->resolveJson)) {
            diags_.error(span, "\"" + specifier +
                                   "\" is a JSON file, which an import must say: add with { type: "
                                   "\"json\" }, or set resolveJsonModule in the tsconfig.json");
            return false;
        }
        if (isFileless(target)) {
            if (!loadFileless(target, span, targetId)) return false;
        } else if (attributed || json) {
            if (!loadData(target, kind, span, targetId)) return false;
        } else if (!load(target, span, targetId,
                         how == RequestKind::Require ? Arrival::Require : Arrival::Import)) {
            return false;
        }
        file.deps[edge] = targetId;
        return true;
    }

    // A .json file no host loader has claimed the extension of.
    bool isJsonModule(const std::filesystem::path& path) const {
        return path.extension() == ".json" &&
               std::find(options_.extraExtensions.begin(), options_.extraExtensions.end(), ".json") ==
                   options_.extraExtensions.end();
    }

    // A `require("…")` of a CommonJS file. One that finds nothing is not an
    // error of the program: packages ask for optional ones inside a `try`, and
    // the call throws what resolution said. A file it does find is part of the
    // program and has to compile.
    bool followRequire(ModuleFile& file, const std::string& specifier) {
        Span span;
        span.file = file.id;
        const ProjectConfig* config = nullptr;
        if (!reader_.configure(resolvesFrom(file), span, diags_, config)) return false;
        const Request request =
            reader_.request(specifier, resolvesFrom(file), RequestKind::Require, config);
        RequireTarget edge;
        DiagnosticSink scratch;
        std::filesystem::path target;
        if (!resolveSpecifier(request, options_.moduleRoots, span, scratch, target)) {
            edge.error = scratch.all().empty() ? std::string() : scratch.all().front().message;
            logEdge(request, {});
        } else {
            logEdge(request, target);
            const bool loaded = isFileless(target) ? loadFileless(target, span, edge.module)
                                : isJsonModule(target)
                                    ? loadData(target, DataKind::Json, span, edge.module)
                                    : load(target, span, edge.module, Arrival::Require);
            if (!loaded) return false;
            edge.found = true;
        }
        file.commonjs->targets[specifier] = std::move(edge);
        return true;
    }

    SourceSet& sources_;
    DiagnosticSink& diags_;
    Graph& graph_;
    const ModuleOptions& options_;
    FileReader reader_;
    std::map<std::string, uint16_t> byPath_;
};

void publishAsAsked(Graph& graph, const ModuleOptions& options) {
    if (!options.importsAtRun || options.madeByImport) return;
    graph.publishModules &= graph.importsAtRun;
    // A Script is in no module map.
    graph.publishEntry &= graph.importsAtRun && hasImportOrExport(*graph.modules[0]->ast);
}

// The loaded graph as a program, or the plan of its steps (ModuleOptions::plan).
std::unique_ptr<ast::Module> linked(Graph& graph, SourceSet& sources, DiagnosticSink& diags,
                                    const ModuleOptions& options) {
    const bool inSteps = options.plan && planEvaluation(graph, *options.plan);
    if (inSteps && options.publishEntry && hasImportOrExport(*graph.modules[0]->ast)) {
        options.plan->entryPath = graph.modules[0]->displayName;
    }
    auto merged = std::make_unique<ast::Module>();
    merged->name = graph.modules[0]->displayName;
    // In steps too: what does not link is said before anything runs.
    const bool links = linkGraph(graph, sources, diags, *merged);
    if (!links && options.plan) *options.plan = {};
    if (links && !inSteps && options.dependencyLog && graph.publishModules) {
        for (const uint16_t id : graph.evaluationOrder) {
            const ModuleFile& file = *graph.modules[id];
            if (!file.isExternal && (id != 0 || graph.publishEntry)) {
                options.dependencyLog->publishedModules.push_back(file.displayName);
            }
        }
    }
    return links && !inSteps ? std::move(merged) : nullptr;
}

}  // namespace

bool loadGraph(const std::string& entryPath, SourceSet& sources, DiagnosticSink& diags,
               Graph& out, const ModuleOptions& options) {
    ModuleOptions effectiveOptions = options;
    if (!effectiveOptions.importMapPath.empty()) {
        std::string err;
        if (!loadImportMap(effectiveOptions.importMapPath, effectiveOptions.moduleRoots, err)) {
            sources.add(effectiveOptions.importMapPath, "");
            diags.error(Span{}, err);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::path entry = std::filesystem::weakly_canonical(entryPath, ec);
    if (ec) entry = entryPath;
    if (!std::filesystem::exists(entry, ec)) {
        // No buffer has been added yet, so give the sink something to render
        // against: an empty buffer named for the file the user asked for.
        sources.add(entryPath, "");
        diags.error(Span{}, "cannot read " + entryPath);
        return false;
    }
    uint16_t entryId = 0;
    out.part = effectiveOptions.part;
    out.unit = out.part ? out.part->unit : entryPath;
    out.publishModules = effectiveOptions.publishModules;
    out.publishEntry = effectiveOptions.publishModules && effectiveOptions.publishEntry;
    if (effectiveOptions.dependencyLog) {
        effectiveOptions.dependencyLog->extraExtensions = effectiveOptions.extraExtensions;
        effectiveOptions.dependencyLog->settings = effectiveOptions.settings;
    }
    Loader loader(sources, diags, out, effectiveOptions);
    if (!loader.load(entry, Span{}, entryId)) return false;
    if (!finishCommonJs(out, diags)) return false;
    publishAsAsked(out, effectiveOptions);
    loader.resolveTypeSpecifiers();
    return entryId == 0;
}

std::unique_ptr<ast::Module> loadProgram(const std::string& entryPath, SourceSet& sources,
                                         DiagnosticSink& diags,
                                         const ModuleOptions& options) {
    Graph graph;
    if (!loadGraph(entryPath, sources, diags, graph, options)) return nullptr;
    return linked(graph, sources, diags, options);
}

bool loadGraphSource(const std::string& code, const std::string& entryPath,
                     SourceSet& sources, DiagnosticSink& diags,
                     Graph& out, const ModuleOptions& options) {
    ModuleOptions effectiveOptions = options;
    if (!effectiveOptions.importMapPath.empty()) {
        std::string err;
        if (!loadImportMap(effectiveOptions.importMapPath, effectiveOptions.moduleRoots, err)) {
            sources.add(effectiveOptions.importMapPath, "");
            diags.error(Span{}, err);
            return false;
        }
    }
    const std::string dispName = entryPath.empty() ? "<eval>" : entryPath;
    std::filesystem::path entry(dispName);
    uint16_t entryId = 0;
    out.part = effectiveOptions.part;
    out.unit = out.part ? out.part->unit : entryPath;
    out.publishModules = effectiveOptions.publishModules;
    out.publishEntry = effectiveOptions.publishModules && effectiveOptions.publishEntry &&
                       !entryPath.empty();
    if (out.publishEntry) {
        // Keyed as an import of it would resolve (resolve.cpp canonicalizes
        // every specifier it resolves), or the published entry is a key no
        // later unit ever asks for.
        std::error_code ec;
        std::filesystem::path canonical = std::filesystem::weakly_canonical(entry, ec);
        if (!ec) entry = canonical;
    }
    if (effectiveOptions.dependencyLog) {
        effectiveOptions.dependencyLog->extraExtensions = effectiveOptions.extraExtensions;
        effectiveOptions.dependencyLog->settings = effectiveOptions.settings;
    }
    Loader loader(sources, diags, out, effectiveOptions);
    if (!loader.loadSource(entry, code, Span{}, entryId)) return false;
    if (!finishCommonJs(out, diags)) return false;
    publishAsAsked(out, effectiveOptions);
    loader.resolveTypeSpecifiers();
    return entryId == 0;
}

std::unique_ptr<ast::Module> loadProgramSource(const std::string& code,
                                               const std::string& entryPath,
                                               SourceSet& sources,
                                               DiagnosticSink& diags,
                                               const ModuleOptions& options) {
    Graph graph;
    if (!loadGraphSource(code, entryPath, sources, diags, graph, options)) return nullptr;
    return linked(graph, sources, diags, options);
}

}  // namespace bronze::modules
