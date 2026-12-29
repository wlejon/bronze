#pragma once

// Internal linker structures and Linker class declaration shared between
// link.cpp and link_exports.cpp.

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "modules/graph.h"
#include "support/diagnostics.h"
#include "support/source.h"

namespace bronze::modules {

// A name in the one flat namespace. The `.` is what makes a collision
// impossible: it cannot occur in a JavaScript identifier, so a renamed name
// can never be a name the source wrote. The ENTRY file is not renamed, so a
// single-file build produces exactly the IL it produced before modules
// existed — which is what 121 pinned oracle cases and every pinned IL dump
// depend on.
inline std::string canonicalName(uint16_t moduleId, const std::string& local) {
    if (moduleId == 0) return local;
    return "mod" + std::to_string(moduleId) + "." + local;
}

struct ExportEntry {
    // An export of a name this module declares.
    std::string localName;
    // An export that names another module's export (`export { x } from`, and
    // every name a bare `export * from` contributes).
    bool indirect = false;
    uint16_t targetModule = 0;
    std::string targetName;
    // A name `export * from` contributes, and every module one of this file's
    // stars offers it from. What it names, if anything, is `resolveExport`'s
    // to say.
    bool fromStar = false;
    std::vector<uint16_t> starFrom;
    Span span;
};

struct ImportBinding {
    uint16_t module = 0;
    std::string exportName;
    bool isNamespace = false;
    Span span;
};

struct ModuleInfo {
    // Export names in SOURCE order. The namespace object's property order is
    // this order, and a `.expected` file is a byte comparison, so it has to be
    // a function of the source and not of a hash table.
    std::vector<std::string> exportOrder;
    std::map<std::string, ExportEntry> exports;
    std::map<std::string, ImportBinding> imports;  // local binding -> what it names
    std::set<std::string> localNames;
    // Local bindings holding a module namespace object this file must
    // synthesize: (local name, the module it mirrors). A `import * as ns`
    // local is written by the source; an `export * as ns from` local is not,
    // and gets a name no source can spell.
    std::vector<std::pair<std::string, uint16_t>> namespaceLocals;
    // One entry per template-literal `import()` the file writes: the name of
    // the function that turns the runtime string into a promise, and the
    // (specifier, namespace local) pairs it can answer with. The specifiers are
    // what the loader's glob found, so the table holds exactly the files that
    // were on disk at compile time — and a string outside it rejects, which is
    // what a browser does with a 404.
    struct DynPicker {
        std::string local;
        std::string head;
        std::string tail;
        std::vector<std::pair<std::string, std::string>> entries;  // specifier -> ns local
    };
    std::vector<DynPicker> dynPickers;
    std::map<std::string, std::string> renames;
};

class Linker {
public:
    Linker(Graph& graph, SourceSet& sources, DiagnosticSink& diags)
        : graph_(graph), sources_(sources), diags_(diags), info_(graph.modules.size()) {}

    bool run(ast::Module& out);

    // Export/import collection, star export resolution, and renames (link_exports.cpp)
    bool collectLocals(ModuleFile& file);
    bool collectImports(ModuleFile& file);
    bool collectExports(ModuleFile& file);
    bool expandStarExports(ModuleFile& file, bool& changed);
    // Drops from `exportOrder` each starred name that resolves to nothing or to
    // two different bindings: a namespace has no such export (16.2.1.10 step
    // 3.b), and an import of one is an error where it is written. And each
    // re-exported name that is only a type, which linkTypes exports.
    void dropUnresolvedExports(ModuleFile& file);
    bool buildRenames(ModuleFile& file);
    bool resolveExport(uint16_t moduleId, const std::string& name, Span span,
                       DiagnosticSink* report, uint16_t& outModule, std::string& outLocal);
    // 16.2.1.7.2.2 ResolveExport. `seen` is its resolveSet; a request already
    // in it is circular and names nothing.
    struct ResolvedExport {
        enum class Kind { None, Ambiguous, Found } kind = Kind::None;
        uint16_t module = 0;  // None and Ambiguous: where the search ended
        std::string name;     // Found: the local; otherwise the export asked for there
    };
    ResolvedExport resolve(uint16_t moduleId, const std::string& name,
                           std::set<std::pair<uint16_t, std::string>>& seen) const;
    // The names of the entry that another file mentions without declaring:
    // there they are the global object's, so the entry's own are renamed like
    // every other file's.
    void findEntryNamesUsedElsewhere();
    std::string canonicalName(uint16_t moduleId, const std::string& local) const {
        if (moduleId == 0 && entryRenamed_.count(local)) return "mod0." + local;
        return modules::canonicalName(moduleId, local);
    }
    bool addExport(ModuleFile& file, const std::string& exported, ExportEntry entry);

    // TypeScript types (link_types.cpp): every module's type exports, and its
    // type imports bound into its root type scope. Run before the value
    // tables, which consult it to tell an import or export of a type-only
    // name from one of a name nothing declares.
    void linkTypes();
    bool exportsType(uint16_t moduleId, const std::string& name) const;
    ast::TypeDeclPtr moduleTypeNamespace(uint16_t moduleId);
    // A module of the program or a file read for its types alone, by id.
    ModuleFile& typeFile(uint16_t moduleId) const;

    // Synthesis and merging (link.cpp)
    ast::StmtPtr synthesizeNamespace(uint16_t owner, const std::string& local, uint16_t target);
    bool synthesizePicker(uint16_t owner, const ModuleInfo::DynPicker& picker,
                          std::vector<ast::StmtPtr>& out);
    bool synthesizeExternalBindings(uint16_t id, std::vector<ast::StmtPtr>& out);
    bool synthesizePublish(uint16_t id, std::vector<ast::StmtPtr>& out);
    bool synthesizeRan(uint16_t id, std::vector<ast::StmtPtr>& out);
    // By module id: whether the program that evaluates `part` holds it.
    std::vector<bool> partOf(const EvaluationPart& part) const;
    std::string moduleNamespaceName(uint16_t target) const;
    ast::ExprPtr rewriteDynamicImport(uint16_t id, ast::DynamicImportExpr& di);
    bool ensureModuleNamespace(uint16_t target, std::vector<ast::StmtPtr>& out);
    bool emitSynthesized(const std::string& label, const std::string& src,
                         const std::map<std::string, std::string>& renames,
                         std::vector<ast::StmtPtr>& out);

    // CommonJS (link_commonjs.cpp)
    std::string requiredNamespaceName(uint16_t target) const;
    ast::ExprPtr rewriteRequire(uint16_t id, const std::string& name, ast::Call& call);
    bool declareRequired(uint16_t id, std::vector<ast::StmtPtr>& out);
    bool synthesizeCommonJsPublish(uint16_t id, std::vector<ast::StmtPtr>& out);

    Graph& graph_;
    SourceSet& sources_;
    DiagnosticSink& diags_;
    std::vector<ModuleInfo> info_;
    std::set<std::string> entryRenamed_;
    // Whether an assignment was redirected to `kImportWritten`.
    bool importWritten_ = false;
    // Every binding an EXTERNAL module declares and exports, by canonical
    // name: a read of one is a read through the published namespace
    // (graph.h `ExternalRead`). Built once the renames exist.
    std::map<std::string, ExternalRead> liveReads_;
    // The modules whose one namespace object (`moduleNamespaceName`) the merge
    // has already declared. 16.2.1.6.2 GetModuleNamespace creates a module's
    // namespace once and returns that object to every asker, so it is
    // declared at the first place any file needs it and every other asker
    // binds that one.
    std::set<uint16_t> namespaceDeclared_;
    // The ES modules whose view for require() (`requiredNamespaceName`) the
    // merge has declared.
    std::set<uint16_t> requiredDeclared_;
    size_t syntheticCounter_ = 0;
    // By module id: its type exports, and the one declaration standing for
    // the module in a namespace import (`import * as ns`, whose `ns.T` reads
    // the table). Shared, because the declarations outlive the linker in the
    // scopes of the merged module.
    std::vector<std::shared_ptr<ast::TypeExportTable>> typeExports_;
    std::vector<ast::TypeDeclPtr> typeNamespaces_;
};

}  // namespace bronze::modules
