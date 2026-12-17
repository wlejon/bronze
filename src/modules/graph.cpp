// Reading the graph: one file at a time, each parsed exactly once, following
// specifiers depth-first in source order. What comes out is a post-order —
// dependencies before dependents, entry last — which is the ES evaluation
// order, and which stays the answer inside a cycle: 16.2.1.5.3 evaluates each
// member once, on the way out of the walk.

#include <algorithm>
#include <fstream>
#include <sstream>

#include "ast/query_walk.h"
#include "lex/lexer.h"
#include "modules/graph.h"
#include "modules/modules.h"
#include "modules/resolve.h"
#include "parse/parser.h"

namespace bronze::modules {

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
    if (!isModuleFileName(tail)) return false;
    return true;
}

// What the loader says at a dynamic `import()` it will not follow. The text
// names the shape it saw, because the fix differs: a template can be made
// globbable by ending it in a module extension, an identifier cannot.
std::string unfollowedImportMessage(const ast::Expr& specifier) {
    std::string what;
    if (const auto* t = dynamic_cast<const ast::TemplateLit*>(&specifier)) {
        std::string text;
        for (size_t i = 0; i < t->quasis.size(); ++i) {
            if (i > 0) text += "${...}";
            text += t->quasis[i];
        }
        what = "dynamic import() of `" + text + "` is not followed at compile time";
        if (t->exprs.size() == 1 && t->quasis.size() == 2 &&
            t->quasis[0].find('/') != std::string::npos && !isModuleFileName(t->quasis[1])) {
            what += ": the text after the interpolation does not end in a module extension "
                    "(.js, .mjs, .ts, .mts), so the pattern names no bounded set of files";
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
    std::vector<std::pair<std::string, Span>> list;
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
        if (const auto* s = dynamic_cast<const ast::StringLit*>(di.specifier.get())) {
            list.emplace_back(s->value, di.span);
        } else {
            DynamicImportPattern p;
            const auto* t = dynamic_cast<const ast::TemplateLit*>(di.specifier.get());
            if (t && dynamicImportPattern(*t, p.head, p.tail)) {
                p.span = di.span;
                patterns.push_back(std::move(p));
            } else if (di.specifier) {
                unfollowed.emplace_back(unfollowedImportMessage(*di.specifier), di.span);
            }
        }
        scan(di.specifier.get());
    }
};

bool hasModuleDeclaration(const ast::Module& mod) {
    for (const auto& stmt : mod.body) {
        if (dynamic_cast<const ast::ImportDecl*>(stmt.get())) return true;
        if (dynamic_cast<const ast::ExportNamesDecl*>(stmt.get())) return true;
    }
    DynamicImportFinder finder;
    for (const auto& stmt : mod.body) {
        finder.scan(stmt.get());
    }
    return !finder.list.empty() || !finder.patterns.empty();
}

class Loader {
public:
    Loader(SourceSet& sources, DiagnosticSink& diags, Graph& graph, const ModuleOptions& options)
        : sources_(sources), diags_(diags), graph_(graph), options_(options) {}

    bool load(const std::filesystem::path& path, Span importSpan, uint16_t& outId) {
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
                return loadBuffer(path, buffer, importSpan, outId);
            }
        }

        std::string text;
        const bool read = readFile(path, text);
        const SourceBuffer& buffer = sources_.add(path.generic_string(), read ? text : "");
        if (read && options_.dependencyLog) options_.dependencyLog->filesRead.push_back(path.generic_string());
        if (!read) {
            diags_.error(importSpan, "cannot read module " + path.generic_string());
            return false;
        }
        return loadBuffer(path, buffer, importSpan, outId);
    }

    bool loadSource(const std::filesystem::path& path, const std::string& text, Span importSpan, uint16_t& outId) {
        const std::string key = path.generic_string();
        auto known = byPath_.find(key);
        if (known != byPath_.end()) {
            outId = known->second;
            return true;
        }

        const SourceBuffer& buffer = sources_.add(path.generic_string(), text);
        return loadBuffer(path, buffer, importSpan, outId);
    }

    bool loadBuffer(const std::filesystem::path& path, const SourceBuffer& buffer, Span importSpan, uint16_t& outId) {
        if (sources_.size() > kMaxModules) {
            diags_.error(importSpan, "module graph exceeds " + std::to_string(kMaxModules) +
                                         " files; bronze numbers files in 16 bits");
            return false;
        }

        const std::string key = path.generic_string();
        auto file = std::make_unique<ModuleFile>();
        file->id = buffer.fileId();
        file->path = path;
        file->displayName = key;
        // An instance of this file already exists in the realm. Only for a
        // non-entry file: the entry is the program being compiled now, and a
        // driver script run twice must run twice (graph.h states the rule).
        file->isExternal =
            buffer.fileId() != 0 &&
            std::find(options_.externalModules.begin(), options_.externalModules.end(), key) !=
                options_.externalModules.end();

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
        auto parse = [&](bool forceStrict, DiagnosticSink& sink) {
            auto tokens = Lexer(buffer, sink).lex();
            if (sink.hasErrors()) return std::unique_ptr<ast::Module>();
            Parser parser(std::move(tokens), sink, file->id);
            if (file->id == 0) parser.setClassicScriptMarker(options_.classicScriptMarker);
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
                if (!file->ast->strict && hasModuleDeclaration(*file->ast)) {
                    file->ast = parse(/*forceStrict=*/true, diags_);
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
                DiagnosticSink strictSink;
                auto strictAst = parse(/*forceStrict=*/true, strictSink);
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

        for (const auto& stmt : file->ast->body) {
            if (const auto* imp = dynamic_cast<const ast::ImportDecl*>(stmt.get())) {
                file->imports.push_back(imp);
            } else if (const auto* exp = dynamic_cast<const ast::ExportNamesDecl*>(stmt.get())) {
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

private:
    static constexpr size_t kMaxModules = 4000;

    bool loadDependencies(ModuleFile& file) {
        // Imports first, then `export ... from`, each in source order. Both
        // are edges: a re-export needs the target instantiated exactly as an
        // import does.
        for (const auto* imp : file.imports) {
            if (!follow(file, imp->specifier, imp->specifierSpan)) return false;
        }
        for (const auto* exp : file.exports) {
            if (!exp->hasFrom) continue;
            if (!follow(file, exp->fromSpecifier, exp->fromSpan)) return false;
        }
        DynamicImportFinder finder;
        for (const auto& stmt : file.ast->body) {
            finder.scan(stmt.get());
        }
        for (const auto& item : finder.list) {
            if (!follow(file, item.first, item.second)) return false;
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
            if (!follow(file, specifier, pattern.span)) return false;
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
            if (!resolveSpecifier(specifier, resolvesFrom(file), Span{}, scratch, target,
                                  options_.moduleRoots, options_.extraExtensions)) {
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
        if (!readFile(path, text)) return false;
        auto file = std::make_unique<ModuleFile>();
        file->id = static_cast<uint16_t>(id);
        file->path = path;
        file->displayName = path.generic_string();
        file->typeSource = std::make_unique<SourceBuffer>(file->displayName, std::move(text));
        DiagnosticSink scratch;
        auto tokens = Lexer(*file->typeSource, scratch).lex();
        if (scratch.hasErrors()) return false;
        file->ast = Parser(std::move(tokens), scratch).parseModule(file->displayName, true);
        if (!file->ast || scratch.hasErrors()) return false;
        for (const auto& stmt : file->ast->body) {
            if (const auto* imp = dynamic_cast<const ast::ImportDecl*>(stmt.get())) {
                file->imports.push_back(imp);
            } else if (const auto* exp = dynamic_cast<const ast::ExportNamesDecl*>(stmt.get())) {
                file->exports.push_back(exp);
            }
        }
        byPath_[file->displayName] = file->id;
        outId = file->id;
        graph_.typeModules.push_back(std::move(file));
        return true;
    }

public:

private:
    // The path a file's specifiers resolve from: its own, except for an entry
    // the host says lives elsewhere (see `ModuleOptions::entryResolvesAs`).
    const std::filesystem::path& resolvesFrom(const ModuleFile& file) const {
        if (file.id == 0 && !options_.entryResolvesAs.empty()) return options_.entryResolvesAs;
        return file.path;
    }

    bool follow(ModuleFile& file, const std::string& specifier, Span span) {
        if (file.deps.count(specifier)) return true;  // the same specifier twice is one edge
        std::filesystem::path target;
        if (!resolveSpecifier(specifier, resolvesFrom(file), span, diags_, target,
                              options_.moduleRoots, options_.extraExtensions)) return false;
        if (options_.dependencyLog && specifier.rfind("./", 0) != 0 && specifier.rfind("../", 0) != 0) {
            options_.dependencyLog->edges.push_back(
                {specifier, resolvesFrom(file).generic_string(), target.generic_string()});
        }
        uint16_t targetId = 0;
        if (!load(target, span, targetId)) return false;
        file.deps[specifier] = targetId;
        return true;
    }

    SourceSet& sources_;
    DiagnosticSink& diags_;
    Graph& graph_;
    const ModuleOptions& options_;
    std::map<std::string, uint16_t> byPath_;
};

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
    out.publishModules = effectiveOptions.publishModules;
    out.publishEntry = effectiveOptions.publishModules && effectiveOptions.publishEntry;
    if (effectiveOptions.dependencyLog) {
        effectiveOptions.dependencyLog->extraExtensions = effectiveOptions.extraExtensions;
    }
    Loader loader(sources, diags, out, effectiveOptions);
    if (!loader.load(entry, Span{}, entryId)) return false;
    loader.resolveTypeSpecifiers();
    return entryId == 0;
}

std::unique_ptr<ast::Module> loadProgram(const std::string& entryPath, SourceSet& sources,
                                         DiagnosticSink& diags,
                                         const ModuleOptions& options) {
    Graph graph;
    if (!loadGraph(entryPath, sources, diags, graph, options)) return nullptr;

    auto merged = std::make_unique<ast::Module>();
    merged->name = graph.modules[0]->displayName;
    if (!linkGraph(graph, sources, diags, *merged)) return nullptr;
    return merged;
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
    Loader loader(sources, diags, out, effectiveOptions);
    if (!loader.loadSource(entry, code, Span{}, entryId)) return false;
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

    auto merged = std::make_unique<ast::Module>();
    merged->name = graph.modules[0]->displayName;
    if (!linkGraph(graph, sources, diags, *merged)) return nullptr;
    return merged;
}

}  // namespace bronze::modules
