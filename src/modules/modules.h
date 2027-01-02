#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.h"
#include "support/debug_script.h"
#include "support/diagnostics.h"
#include "support/source.h"

// The module graph. A bronze build used to be one file; it is now an entry file
// plus everything it reaches through `import`, `export ... from` and, from a
// CommonJS file, `require`.
//
// Everything modules mean stops at this boundary. What comes out is ONE
// `ast::Module` — the graph flattened in evaluation order, with every non-entry
// file's module-level bindings renamed into a single namespace — so inference,
// lowering, the IL and the backend see the single-file program they saw before
// this existed.
//
// A CYCLE survives that flattening because the flattening keeps the two things
// that make one well defined: every module's function declarations are hoisted
// before any body runs (`lower()` lifts them all out of the statement list),
// and every module's lexical bindings hold the uninitialized marker until
// their own declaration is reached. So a cycle crossed by function
// declarations works and a cycle that reads a `let` too early is 9.1.1.1.6's
// ReferenceError — which is what ECMA-262 says about each.
namespace bronze::modules {

struct ModuleRoot {
    std::string prefix;
    std::filesystem::path target;
};

// What the command line or the host says about a program's files, over what
// their tsconfig.json or jsconfig.json says and under a file's own pragma
// comments.
struct CompileSettings {
    // The configuration every file outside node_modules uses; empty looks for
    // a tsconfig.json or jsconfig.json beside each file and then upward.
    std::string tsconfigPath;
    // Conditions tried in `exports` and `imports` maps beside bronze's own.
    std::vector<std::string> conditions;
    // A development build: the `development` condition in place of
    // `production`, `process.env.NODE_ENV` as "development" in packages, and
    // jsxDEV from the development JSX runtime.
    bool development = false;
    // An entry that uses `require` and `module` is a CommonJS module whatever
    // its extension. Off, only a `.cjs` or `.cts` entry is one: a host's
    // script may have a `require` of the host's own.
    bool commonJsEntry = false;
    std::optional<bool> classicJsx;
    std::string jsxImportSource;
    std::string jsxFactory;
    std::string jsxFragmentFactory;

    // Everything above as one string, for the key of a compile.
    std::string key() const;
};

// What a load's OUTPUT depends on beyond the text of the files it read (which
// the SourceSet already holds): the directory listings behind a template-literal
// `import()` glob, the configuration that governs each directory, and every
// resolution that searched for its file, which reads module roots,
// `node_modules` and `package.json` files along the way. A relative import that
// was only joined (resolve.cpp) needs no entry: only its target's text can
// change it.
//
// Filled by a load when `ModuleOptions::dependencyLog` is set, and re-checked by
// `dependenciesUnchanged` — the on-disk code cache's proof that a program it
// stored would still be the program a fresh load builds.
struct DependencyLog {
    struct Glob {
        std::string dirSpecifier;  // the head up to its last '/', as written
        std::string importer;      // the path it resolved from
        std::string namePrefix;
        std::string tail;
        std::vector<std::string> names;  // the sorted matches found
    };
    struct Edge {
        std::string specifier;
        std::string importer;
        // generic_string of the resolved path; empty for a `require` that
        // found nothing, which is an error only when the program runs it.
        std::string target;
        bool require = false;
        bool anyFile = false;  // the import had an attribute
    };
    // One directory of the program, as one of its files saw it.
    struct Context {
        std::string file;
        std::string configuration;  // the tsconfig.json governing it, or ""
        std::string fingerprint;    // of that configuration's texts and the package's type
    };
    std::vector<Glob> globs;
    std::vector<Edge> edges;
    std::vector<Context> contexts;
    CompileSettings settings;
    // The SourceSet names of the buffers read from disk. Every other buffer
    // (the in-memory entry, text the linker synthesizes) is not a file.
    std::vector<std::string> filesRead;
    // Files read only for the types they declare: none of their code is in
    // the program, but the host is asked before each is read all the same.
    std::vector<std::string> typeFilesRead;
    // In-memory only (not stored in .bzc): modules published to the realm's
    // registry when linked with publishModules (offline code-cache builder).
    std::vector<std::string> publishedModules;
    // Which non-code extensions a specifier could name (ModuleOptions).
    std::vector<std::string> extraExtensions;
    bool usedCustomLoader = false;
};

struct CustomModuleResult {
    bool handled = false;
    std::string jsSource;
    std::vector<std::string> extraFilesRead;
    std::string error;
};
using CustomModuleLoader = std::function<CustomModuleResult(const std::filesystem::path& resolvedPath)>;
// Asked before a module file (or a directory a dynamic-import pattern lists)
// is read: "" to read it, else the refusal, reported where it was imported.
// A host's access gate goes here, so every module the program reaches is
// checked where it is read, as the resolver found it — not only a dynamic
// import's specifier, and not the specifier's text.
using ModuleAccessCheck = std::function<std::string(const std::filesystem::path& resolvedPath)>;

// True when every glob in `log` still lists the same names, every directory is
// configured as it was and every edge still resolves to the same file. The file
// TEXTS are the caller's to compare.
bool dependenciesUnchanged(const DependencyLog& log, const std::vector<ModuleRoot>& moduleRoots);

// A log's edges, contexts and settings as bytes, and back. False for bytes that
// are not whole.
std::string packResolutions(const DependencyLog& log);
bool unpackResolutions(std::string_view bytes, DependencyLog& log);

// How a graph is evaluated in which a module awaits at its top level and others
// come after it (ECMA-262 16.2.1.6.1.3): those that import it wait for it, and
// the rest do not. Each step is a program of its own, and nothing else runs
// between its modules.
struct EvaluationStep {
    std::vector<std::string> modules;  // by path, the entry apart
    std::vector<std::string> data;     // JSON, text and byte modules, likewise
    bool entry = false;
    std::vector<size_t> needs;          // the steps it imports from
    std::vector<size_t> after;          // those of them it has to wait for
    std::vector<std::string> waitsFor;  // and the modules other programs are still evaluating
};
struct EvaluationPlan {
    std::vector<EvaluationStep> steps;  // in the order they start; none: the graph is one program
    std::string entryPath;              // what the entry is published as, "" for not at all
    std::map<std::string, std::vector<std::string>> imports;  // by path: the modules each imports
};
// The step a program evaluates, of the graph it is compiled with.
struct EvaluationPart {
    std::vector<std::string> modules;
    bool entry = false;
    std::string unit;  // what the realm's module registry knows the program by
};

struct ModuleOptions {
    std::vector<ModuleRoot> moduleRoots;
    std::string importMapPath;
    // Where the ENTRY file's own specifiers resolve from, when the file on disk
    // is not where the program lives: a host that compiles a document's inline
    // script writes it to a temp file, and `./x.js` in that script means the
    // file beside the document, not one beside the temp file. Empty means the
    // entry resolves from its own path like every other module. Only the entry
    // is affected — a module it imports is a real file and resolves from where
    // it is.
    std::filesystem::path entryResolvesAs;
    // The entry is a classic script, or a joined unit of them
    // (ast::Module::classicScript).
    bool classicScript = false;
    // The entry is the text of an `eval` (ast::Module::evalCode).
    std::optional<std::string> evalCode;
    // The entry is a joined unit of classic scripts, each after a statement
    // `globalThis.<marker> = <n>;` (EvalOptions::classicScriptMarker): the
    // Directive Prologue right after each marker is that script's own, so a
    // `"use strict"` there makes that script strict and no other
    // (ast::Module::scriptStrictness). Empty: one Script.
    std::string classicScriptMarker;
    // The REALM's module registry, when the host wants this unit to share
    // module instances with the units compiled beside it
    // (runtime/module_registry.h says why that is a thing at all).
    //
    // `publishModules` makes every file this unit evaluates leave a namespace
    // object behind under its canonical path. `externalModules` is the set of
    // canonical paths some earlier unit already left one for: such a file is
    // still parsed, for its export names, but contributes no statements —
    // its exports are bound from the registry instead, so the importing code
    // sees the instance that exists rather than a second one.
    //
    // Off by default, because a standalone program is one unit and a registry
    // it never reads is a namespace object per module for nothing.
    bool publishModules = false;
    std::vector<std::string> externalModules;
    // Those of `externalModules` whose statements have not all run: this unit
    // is part of a cycle of imports, and reads each of their exports where it
    // uses it, since one may not be initialized yet.
    std::vector<std::string> runningModules;
    // An `import()` is left to the run (runtime/host_globals.h
    // DynamicImportHost): its module is loaded, evaluated and refused when the
    // call is made, as ECMA-262 has it, rather than being part of this
    // program. And with `publishModules`, only a program that has one publishes
    // its modules, unless it is itself the program an `import()` made.
    bool importsAtRun = false;
    bool madeByImport = false;
    // Set: where the graph has to be evaluated in steps, they go here and there
    // is no program (loadProgram answers null, with nothing diagnosed).
    EvaluationPlan* plan = nullptr;
    // Set: the program is this step of the graph alone.
    std::optional<EvaluationPart> part;
    // Publish the ENTRY as well (with `publishModules`). The entry is normally
    // the program being run, not an instance anyone imports — a driver script
    // run twice must run twice. A host's `<script type="module" src=x.js>` is
    // different: it IS the module instance for x.js, and a later unit's
    // `import "x.js"` must bind it rather than run the page's boot again. The
    // entry is then keyed by its canonical path, the key an import resolves to.
    // Only for an entry that is a real file; inline script text has no URL a
    // module could be imported by.
    bool publishEntry = false;
    // Filled with what the load depended on (see DependencyLog). Null: nothing
    // is recorded. Last, so positional initializers of the fields above keep
    // their meaning.
    DependencyLog* dependencyLog = nullptr;
    std::vector<std::string> extraExtensions;
    CustomModuleLoader customLoader;
    ModuleAccessCheck accessCheck;
    CompileSettings settings;
    // Set, the program is compiled for debugging (modules/instrument.h) and
    // each file's description goes here.
    DebugScriptSink debugScripts;
};

// Loads an import map from a JSON file, resolving relative target paths relative
// to the directory containing the import map JSON file, and appending the resulting
// ModuleRoot entries to `outRoots`.
//
// Returns true on success; on error returns false and sets `err`.
bool loadImportMap(const std::filesystem::path& path, std::vector<ModuleRoot>& outRoots,
                   std::string& err);

// Reads, parses and links the graph rooted at `entryPath`. Every file read is
// appended to `sources` (the entry first, so it is file 0), which the caller
// owns because diagnostics have to render against it even when this fails.
//
// Null on a diagnosed error.
std::unique_ptr<ast::Module> loadProgram(const std::string& entryPath, SourceSet& sources,
                                         DiagnosticSink& diags,
                                         const ModuleOptions& options = {});

// Reads, parses and links the graph rooted at in-memory entry `code`.
//
// Null on a diagnosed error.
std::unique_ptr<ast::Module> loadProgramSource(const std::string& code,
                                               const std::string& entryPath,
                                               SourceSet& sources,
                                               DiagnosticSink& diags,
                                               const ModuleOptions& options = {});

// A specifier as written, and the file it was written in, to the file it names.
// Relative (`./x.js`), BARE (`lib`, `@scope/pkg/sub.js`, resolved by walking
// `node_modules` upward and reading the package's `package.json`) or `#name`, a
// key of the importing package's `imports` map; an absolute path, a URL and a
// `node:` module are each a named error — see `resolve.h`. False on a diagnosed
// error.
bool resolveSpecifier(const std::string& specifier, const std::filesystem::path& importerPath,
                      Span span, DiagnosticSink& diags, std::filesystem::path& out,
                      const std::vector<ModuleRoot>& moduleRoots = {},
                      const std::vector<std::string>& extraExtensions = {});

// `specifier` as an import in `importer` would resolve it, for a program that
// asks as it runs: the file's generic path, or "" with `error` set. `names` is
// whether it names a module at all, which one of the host's, having no file, does.
std::string resolveForProgram(const std::string& specifier, const std::filesystem::path& importer,
                              const std::vector<ModuleRoot>& moduleRoots,
                              const std::vector<std::string>& extraExtensions,
                              const CompileSettings& settings, std::string& error,
                              bool* names = nullptr);

// The DIRECTORY a specifier prefix names — `./panels/`, `three/addons/loaders/`
// — honouring module roots and the import map exactly as a full specifier
// would. False when the head names no directory, which is deliberately not a
// diagnosed error: its only caller is the template-literal glob, where "no
// such directory" and "the glob matched nothing" are the same answer and
// neither is a reason to fail a build.
bool resolveSpecifierDirectory(const std::string& dirSpecifier,
                               const std::filesystem::path& importerPath,
                               const std::vector<ModuleRoot>& moduleRoots,
                               std::filesystem::path& out);

}  // namespace bronze::modules
