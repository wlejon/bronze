#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "modules/commonjs.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"

// The loaded graph, shared between the loader that builds it and the linker
// that reads it. Not part of `modules.h`: nothing outside this module has any
// business knowing that a build read more than one file.
namespace bronze::modules {

// A dynamic `import()` whose specifier is a TEMPLATE LITERAL with a static
// head and tail — `import(`./Sidebar.Geometry.${type}.js`)`. A compiler that
// waits for the runtime string has nothing to compile; what it CAN do is what
// the directory says, which is the same thing a browser would find when the
// string finally arrives. So the head and tail become a glob, every file in
// that directory matching it joins the graph, and the call becomes a lookup in
// a table of exactly those specifiers. A string the table does not hold
// rejects, which is what a browser does with a 404.
//
// Only the FIRST interpolation is used as the wildcard and the tail must
// contain no path separator, so the pattern can never reach outside the one
// directory the head names.
struct DynamicImportPattern {
    std::string head;                   // specifier text before the first `${`
    std::string tail;                   // specifier text after it
    Span span;
    std::string attributeType;          // of `{ with: { type: … } }`, or ""
    // Every concrete specifier the glob found, in directory order. Each is an
    // edge of `ModuleFile::deps`, so the linker reaches its target through
    // the same table an ordinary specifier uses.
    std::vector<std::string> specifiers;
};

// An import's edge: its specifier and its attribute's type, which is part of
// what a specifier names. One file may import "./a.json" as JSON and as text.
inline std::string edgeKey(const std::string& specifier, const std::string& attributeType) {
    return attributeType.empty() ? specifier : specifier + '\n' + attributeType;
}
// `import x = require("y")` resolves as a require does, which may be to
// another file than `import "y"` in the same text.
inline std::string edgeKey(const ast::ImportDecl& decl) {
    return edgeKey(decl.specifier, decl.isRequire ? std::string("=require") : decl.attributeType);
}

struct ModuleFile {
    uint16_t id = 0;
    std::filesystem::path path;
    std::string displayName;  // what a diagnostic calls it
    // This file's instance already exists in the realm: an earlier compilation
    // unit published a namespace for it (runtime/module_registry.h), and
    // `ModuleOptions::externalModules` named the path. It is still READ and
    // PARSED — the importing files need its export names, and its export table
    // is what resolves them — but it contributes no statements to the merged
    // program. The linker binds each of its exports from the registry instead,
    // so an importer reads the instance that exists rather than making a second
    // one. Never true of the entry: the entry is the program being run now.
    bool isExternal = false;
    bool isRunning = false;  // external, and one of ModuleOptions::runningModules
    std::unique_ptr<ast::Module> ast;
    // The top-level import and export nodes, in source order, borrowed from
    // `ast`. Source order is what makes the load deterministic: the DFS follows
    // the specifiers in the order they were written (a graph is a new place for
    // an iteration order to reach an output path).
    std::vector<const ast::ImportDecl*> imports;
    std::vector<const ast::ExportNamesDecl*> exports;
    // What an import names (`edgeKey`) -> the module it resolved to. An
    // ordered map: it is only ever looked up, but a graph is exactly the kind
    // of thing that grows an iteration over it later.
    std::map<std::string, uint16_t> deps;
    // The specifiers only TYPE imports and exports name (`import type`,
    // `export type … from`), resolved to a module the graph loaded for some
    // other reason. Such a specifier is not an edge — nothing of it exists at
    // run time, so it is never loaded on its own account — and one naming a
    // file nothing else imports stays out of this map: its types hint
    // nothing.
    std::map<std::string, uint16_t> typeDeps;
    // The template-literal dynamic imports this file writes, in source order,
    // and what each one's directory held at compile time. See
    // `dynamicImportPattern` below for what makes a template one of these.
    std::vector<DynamicImportPattern> dynPatterns;
    // A file of Graph::typeModules owns its text here rather than in the
    // program's SourceSet, since none of it is compiled.
    std::unique_ptr<SourceBuffer> typeSource;
    // A CommonJS, JSON, text or bytes file (commonjs.h); null for an ES
    // module. `deps` holds the files' imports only, a require's target is here.
    std::unique_ptr<CommonJsFile> commonjs;
};

struct Graph {
    std::vector<std::unique_ptr<ModuleFile>> modules;  // indexed by id
    // Files read only for the types they declare: the targets of type-only
    // specifiers that no value edge reached. Never linked as code. Their ids
    // continue after `modules` (typeModules[id - modules.size()]), and only
    // `typeDeps` ever names one.
    std::vector<std::unique_ptr<ModuleFile>> typeModules;
    // Post-order of the depth-first walk: a module's dependencies come before
    // it, and the entry is last. A CYCLE has no such order — that is what a
    // cycle is — and the post-order is the answer 16.2.1.5.3 gives anyway: the
    // member of the cycle the walk left first runs first, and a binding a
    // later member has not initialized yet is in its temporal dead zone rather
    // than absent.
    std::vector<uint16_t> evaluationOrder;
    // `ModuleOptions::publishModules`, carried to the linker: every non-entry
    // file this unit evaluates leaves a module namespace in the realm's
    // registry under its canonical path, so a unit compiled later in the same
    // realm can bind that instance instead of building its own.
    bool publishModules = false;
    // `ModuleOptions::publishEntry`, carried the same way: the entry is
    // published too, under its canonical path.
    bool publishEntry = false;
    // The entry as the caller named it: what the realm's module registry knows
    // the running program by (ModuleInstance::unit).
    std::string unit;
    // Some file has an `import()` that the run will answer.
    bool importsAtRun = false;
    // `ModuleOptions::part`.
    std::optional<EvaluationPart> part;
};

// The modules a file's imports and re-exports name, in source order. (An
// `import()` is evaluated by itself.)
std::vector<uint16_t> importedModules(const ModuleFile& file);

// By module id: the modules that have been evaluated when its statements have
// run. Itself, or for the last of a cycle of imports the whole cycle.
std::vector<std::vector<uint16_t>> evaluatedAfter(const Graph& graph);

// `ModuleOptions::plan`. False, and no steps, where the program is one.
bool planEvaluation(const Graph& graph, EvaluationPlan& plan);

// Reads, lexes and parses the entry and everything it reaches. False on a
// diagnosed error, which includes an unresolvable specifier.
bool loadGraph(const std::string& entryPath, SourceSet& sources, DiagnosticSink& diags,
               Graph& out, const ModuleOptions& options = {});

bool loadGraphSource(const std::string& code, const std::string& entryPath,
                     SourceSet& sources, DiagnosticSink& diags,
                     Graph& out, const ModuleOptions& options = {});

// The head/tail of a template-literal specifier, or false when the template is
// not one this compiler can turn into a glob: no interpolation at all (then it
// is just a string), a head that names no directory, a tail carrying a path
// separator, or a tail that does not end in a module extension (then the
// interpolation is bounded by nothing, and the call is the runtime's). Shared
// by the loader, which globs with it, and the linker, which builds the lookup
// table from the same reading.
bool dynamicImportPattern(const ast::TemplateLit& tpl, std::string& head, std::string& tail);

// Links the loaded graph into `out`: export tables, import bindings, the
// renaming, the namespace objects, and the concatenation in evaluation order.
// False on a diagnosed error.
bool linkGraph(Graph& graph, SourceSet& sources, DiagnosticSink& diags, ast::Module& out);

// Renames every reference that resolves to the file's MODULE scope, per
// `renames`, and stamps `fileId` onto every span the walk reaches.
//
// `importedBindings` are this file's import bindings — every `import { x }`,
// `import d`, `import * as ns` local — mapped to the module each names. An
// ASSIGNMENT to one is made to `kImportWritten` instead, because 16.2.1.6.1
// CreateImportBinding makes an import an immutable indirect binding: the local
// is a view of another module's slot, and linking has renamed it to that slot,
// so the write would otherwise store into the exporting module's binding.
// `importWritten` then reports that the constant has to be declared.
//
// A node kind the walk does not know is an internal error, not a subtree left
// alone: leaving one alone is a reference that keeps a name the linker has
// moved, and the two failure modes are a wrong binding and a wrong shadow —
// both silent.
//
// `liveReads` turns a READ of an EXTERNAL module's export into a read through
// the namespace an earlier unit published (graph.h `ModuleFile::isExternal`).
// It is keyed by the export's CANONICAL name — what the rename has just made
// the reference — so it applies to exactly the references that resolved to
// that binding. The binding itself is a snapshot the linker takes when the
// unit starts; an import is a LIVE view (16.2.1.6.1 CreateImportBinding), and
// the exporting module's later `y = 2` has to show through it. A call through
// one is rewritten `(0, ns["f"])(...)` so the callee still sees `this`
// undefined, as it would calling the binding.
struct ExternalRead {
    std::string ns;          // canonical name of the published namespace binding
    std::string exportName;  // the property of it to read
};

// `dynImports` replaces an `import()` of a module the graph holds with the
// read of that module's namespace (or of a globbed pattern's lookup table). It
// is called once the specifier has been walked, and returns the replacement —
// already in canonical names, since the walk does not revisit it — or null to
// leave the call to the runtime. Doing it inside this walk rather than in a
// walk of its own means an `import()` is found everywhere a name is renamed:
// in a parameter default, a class field, a destructuring default or target.
using DynamicImportRewrite = std::function<ast::ExprPtr(ast::DynamicImportExpr&)>;

// `calls` sees every call whose callee is a bare name that resolves to the
// file's MODULE scope (`name`, as the source wrote it), once the call's own
// subexpressions have been walked, and returns a replacement for the call or
// null to keep it. The walk is what knows the name is not shadowed there.
using ModuleCallRewrite = std::function<ast::ExprPtr(const std::string& name, ast::Call&)>;

bool renameModuleScope(std::vector<ast::StmtPtr>& stmts,
                       const std::map<std::string, std::string>& renames, uint16_t fileId,
                       const std::map<std::string, std::string>& importedBindings,
                       DiagnosticSink& diags,
                       const std::map<std::string, ExternalRead>* liveReads = nullptr,
                       const DynamicImportRewrite* dynImports = nullptr,
                       const ModuleCallRewrite* calls = nullptr, bool* importWritten = nullptr);

// What an assignment to an import writes instead: a constant the linker
// declares, so the store throws as one to any constant does. No source can
// spell it.
inline constexpr const char* kImportWritten = "*import*";

// esbuild lowers object spread and object rest to calls of helpers it emits
// into the file (`__spreadValues`, `__objRest`), which copy one key at a time
// through `for-in`, `hasOwnProperty.call` and a computed write. Where a file's
// helpers are exactly esbuild's and nothing rebinds them, their calls are
// turned back into the syntax they came from (bundled_spread.cpp).
bool restoreBundledObjectSpread(ModuleFile& file, DiagnosticSink& diags);

}  // namespace bronze::modules
