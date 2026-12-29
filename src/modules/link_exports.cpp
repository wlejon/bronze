// Export/import collection, star export resolution, and rename map generation.

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "ast/queries.h"
#include "ast/ast.h"
#include "ast/query_walk.h"
#include "modules/commonjs.h"
#include "modules/graph.h"
#include "modules/link_internal.h"

namespace bronze::modules {

namespace {

bool exportsModuleValue(const ModuleFile& file) {
    if (file.commonjs) return true;
    for (const auto* exp : file.exports) {
        for (const auto& spec : exp->specifiers) {
            if (spec.exported == "module.exports") return true;
        }
    }
    return false;
}

}  // namespace

bool Linker::addExport(ModuleFile& file, const std::string& exported, ExportEntry entry) {
    ModuleInfo& mi = info_[file.id];
    auto existing = mi.exports.find(exported);
    if (existing != mi.exports.end()) {
        diags_.error(entry.span,
                     "duplicate export '" + exported + "' in " + file.displayName);
        return false;
    }
    mi.exportOrder.push_back(exported);
    mi.exports.emplace(exported, std::move(entry));
    return true;
}

bool Linker::collectLocals(ModuleFile& file) {
    ModuleInfo& mi = info_[file.id];
    for (const auto& name : ast::getScopeDeclarations(file.ast->body)) mi.localNames.insert(name);
    // A `var` written inside a top-level block is a module-level binding
    // wherever it is spelled, so it is renamed with the others; leaving it
    // alone would make it collide with another file's `var` of the same name.
    for (const auto& name : ast::getHoistedVarDeclarations(file.ast->body)) {
        mi.localNames.insert(name);
    }
    return true;
}

bool Linker::collectImports(ModuleFile& file) {
    ModuleInfo& mi = info_[file.id];
    for (const auto* imp : file.imports) {
        const uint16_t target = file.deps.at(edgeKey(*imp));
        for (const auto& spec : imp->specifiers) {
            if (mi.imports.count(spec.local)) {
                diags_.error(spec.span, "duplicate import binding '" + spec.local + "' in " +
                                            file.displayName);
                return false;
            }
            if (mi.localNames.count(spec.local)) {
                diags_.error(spec.span, "'" + spec.local + "' is imported and also declared in " +
                                            file.displayName);
                return false;
            }
            ImportBinding binding;
            binding.module = target;
            binding.exportName = spec.imported;
            binding.isNamespace = spec.isNamespace;
            // `import x = require("./y")` is `module.exports`, which every
            // CommonJS file has and an ES module may export by that name.
            if (imp->isRequire) {
                const ModuleFile& required = *graph_.modules[target];
                binding.isNamespace = !exportsModuleValue(required);
                binding.exportName =
                    required.commonjs && required.commonjs->data ? "default" : "module.exports";
            }
            binding.span = spec.span;
            mi.imports.emplace(spec.local, binding);
            if (binding.isNamespace) mi.namespaceLocals.emplace_back(spec.local, target);
        }
    }

    // The loader's whole-tree walk (graph.cpp `DynamicImportFinder`), so that
    // every `import()` the loader followed gets its namespace local here, from
    // wherever in the file it stands.
    struct DynImportCollector : public ast::detail::IdentVisitor {
        ModuleFile& file;
        ModuleInfo& mi;
        size_t& counter;

        DynImportCollector(ModuleFile& f, ModuleInfo& m, size_t& c)
            : file(f), mi(m), counter(c) {}

        void scan(ast::Node* n) {
            if (n) n->accept(*this);
        }

        void mention(const std::string&) override {}
        using IdentVisitor::visit;
        void visit(const ast::DynamicImportExpr& di) override {
            if (const auto* str = ast::exactAs<const ast::StringLit*>(di.specifier.get())) {
                auto it = file.deps.find(edgeKey(str->value, di.attributeType));
                if (it != file.deps.end()) {
                    const uint16_t target = it->second;
                    bool exists = false;
                    for (const auto& ns : mi.namespaceLocals) {
                        if (ns.second == target) {
                            exists = true;
                            break;
                        }
                    }
                    if (!exists) {
                        const std::string local = "*dyn_ns_" + std::to_string(counter++) + "*";
                        mi.namespaceLocals.emplace_back(local, target);
                    }
                }
            }
            scan(di.specifier.get());
        }
    } dynCollector{file, mi, syntheticCounter_};
    for (const auto& stmt : file.ast->body) {
        dynCollector.scan(stmt.get());
    }

    // The template-literal imports the loader globbed. Each one needs a
    // namespace local per file it matched — the same locals a written specifier
    // would get, and shared with one where a file is reached both ways — plus a
    // picker of its own, because two patterns in a file may glob different
    // directories and must not answer each other's strings.
    for (const auto& pattern : file.dynPatterns) {
        ModuleInfo::DynPicker picker;
        picker.local = "*dyn_pick_" + std::to_string(syntheticCounter_++) + "*";
        picker.head = pattern.head;
        picker.tail = pattern.tail;
        for (const std::string& specifier : pattern.specifiers) {
            auto dep = file.deps.find(edgeKey(specifier, pattern.attributeType));
            if (dep == file.deps.end()) continue;
            const uint16_t target = dep->second;
            std::string local;
            for (const auto& ns : mi.namespaceLocals) {
                if (ns.second == target) {
                    local = ns.first;
                    break;
                }
            }
            if (local.empty()) {
                local = "*dyn_ns_" + std::to_string(syntheticCounter_++) + "*";
                mi.namespaceLocals.emplace_back(local, target);
            }
            picker.entries.emplace_back(specifier, local);
        }
        mi.dynPickers.push_back(std::move(picker));
    }
    return true;
}

bool Linker::collectExports(ModuleFile& file) {
    ModuleInfo& mi = info_[file.id];
    for (const auto* exp : file.exports) {
        if (exp->isStar && exp->starAlias.empty()) continue;  // pass 2

        if (exp->isStar) {
            // `export * as ns from './x'`: one export, bound to a namespace
            // object this file owns. Its local name is deliberately
            // unspellable — no source can name it, and it exists only so that
            // the namespace has somewhere to live.
            const uint16_t target = file.deps.at(edgeKey(exp->fromSpecifier, exp->attributeType));
            const std::string local = "*ns" + std::to_string(syntheticCounter_++) + "*";
            mi.namespaceLocals.emplace_back(local, target);
            ExportEntry entry;
            entry.localName = local;
            entry.span = exp->span;
            if (!addExport(file, exp->starAlias, std::move(entry))) return false;
            continue;
        }

        if (exp->hasFrom) {
            const uint16_t target = file.deps.at(edgeKey(exp->fromSpecifier, exp->attributeType));
            for (const auto& spec : exp->specifiers) {
                ExportEntry entry;
                entry.indirect = true;
                entry.targetModule = target;
                entry.targetName = spec.local;
                entry.span = spec.span;
                if (!addExport(file, spec.exported, std::move(entry))) return false;
            }
            continue;
        }

        for (const auto& spec : exp->specifiers) {
            ExportEntry entry;
            entry.span = spec.span;
            auto imported = mi.imports.find(spec.local);
            if (imported != mi.imports.end()) {
                // Re-exporting a name this file imported. A namespace binding
                // is a real local const, so it exports as one; anything else
                // is the other module's binding and stays indirect, which is
                // what keeps it live through two hops.
                if (imported->second.isNamespace) {
                    entry.localName = spec.local;
                } else {
                    entry.indirect = true;
                    entry.targetModule = imported->second.module;
                    entry.targetName = imported->second.exportName;
                }
            } else if (mi.localNames.count(spec.local)) {
                entry.localName = spec.local;
            } else if (file.ast->rootTypeScope()->decls.count(spec.local)) {
                continue;  // a type of this module's, exported by linkTypes
            } else {
                diags_.error(spec.span, "export '" + spec.local + "' names nothing declared in " +
                                            file.displayName);
                return false;
            }
            if (!addExport(file, spec.exported, std::move(entry))) return false;
        }
    }
    return true;
}

bool Linker::expandStarExports(ModuleFile& file, bool& changed) {
    ModuleInfo& mi = info_[file.id];
    for (const auto* exp : file.exports) {
        if (!exp->isStar || !exp->starAlias.empty()) continue;
        const uint16_t target = file.deps.at(edgeKey(exp->fromSpecifier, exp->attributeType));
        // 16.2.1.7.2.1: `export *` does not re-export `default`, and an
        // explicit export wins over a starred one. The target's table may still
        // be growing (a cycle of stars), so the caller runs this to a fixpoint;
        // by index, as a module that stars itself appends to what is walked.
        for (size_t i = 0; i < info_[target].exportOrder.size(); ++i) {
            const std::string name = info_[target].exportOrder[i];
            if (name == "default") continue;
            auto existing = mi.exports.find(name);
            if (existing == mi.exports.end()) {
                ExportEntry entry;
                entry.indirect = true;
                entry.fromStar = true;
                entry.span = exp->span;
                if (!addExport(file, name, std::move(entry))) return false;
                existing = mi.exports.find(name);
            } else if (!existing->second.fromStar) {
                continue;
            }
            auto& from = existing->second.starFrom;
            if (std::find(from.begin(), from.end(), target) != from.end()) continue;
            from.push_back(target);
            changed = true;
        }
    }
    return true;
}

void Linker::dropUnresolvedExports(ModuleFile& file) {
    ModuleInfo& mi = info_[file.id];
    std::erase_if(mi.exportOrder, [&](const std::string& name) {
        const ExportEntry& entry = mi.exports.at(name);
        if (!entry.fromStar && !(entry.indirect && exportsType(entry.targetModule, entry.targetName))) return false;
        std::set<std::pair<uint16_t, std::string>> seen;
        return resolve(file.id, name, seen).kind != ResolvedExport::Kind::Found;
    });
}

Linker::ResolvedExport Linker::resolve(uint16_t moduleId, const std::string& name,
                                       std::set<std::pair<uint16_t, std::string>>& seen) const {
    using Kind = ResolvedExport::Kind;
    if (!seen.emplace(moduleId, name).second) return {Kind::None, moduleId, name};
    const auto it = info_[moduleId].exports.find(name);
    if (it == info_[moduleId].exports.end()) return {Kind::None, moduleId, name};
    const ExportEntry& entry = it->second;
    if (!entry.indirect) return {Kind::Found, moduleId, entry.localName};
    if (!entry.fromStar) return resolve(entry.targetModule, entry.targetName, seen);

    // The module a local holds the namespace of, or none: two files' names for
    // one module's namespace are one binding.
    const auto namespaceOf = [this](const ResolvedExport& r) -> int {
        for (const auto& ns : info_[r.module].namespaceLocals) {
            if (ns.first == r.name) return ns.second;
        }
        return -1;
    };
    ResolvedExport found{Kind::None, moduleId, name};
    for (const uint16_t target : entry.starFrom) {
        ResolvedExport next = resolve(target, name, seen);
        if (next.kind == Kind::Ambiguous) return next;
        if (next.kind == Kind::None) continue;
        if (found.kind == Kind::None) {
            found = std::move(next);
            continue;
        }
        if (next.module == found.module && next.name == found.name) continue;
        if (const int ns = namespaceOf(found); ns >= 0 && ns == namespaceOf(next)) continue;
        return {Kind::Ambiguous, moduleId, name};
    }
    return found;
}

bool Linker::resolveExport(uint16_t moduleId, const std::string& name, Span span,
                           DiagnosticSink* report, uint16_t& outModule, std::string& outLocal) {
    std::set<std::pair<uint16_t, std::string>> seen;
    ResolvedExport r = resolve(moduleId, name, seen);
    if (r.kind == ResolvedExport::Kind::Found) {
        outModule = r.module;
        outLocal = std::move(r.name);
        return true;
    }
    if (!report) return false;
    const std::string& where = graph_.modules[r.module]->displayName;
    report->error(span, r.kind == ResolvedExport::Kind::Ambiguous
                            ? "ambiguous export '" + r.name + "' in " + where +
                                  ": two 'export * from' sources provide it"
                            : "module " + where + " has no export named '" + r.name + "'");
    return false;
}

void Linker::findEntryNamesUsedElsewhere() {
    const ModuleInfo& entry = info_[0];
    if (graph_.evaluationOrder.size() == 1 || entry.localNames.empty()) return;
    for (const uint16_t id : graph_.evaluationOrder) {
        const ModuleFile& file = *graph_.modules[id];
        if (id == 0 || file.isExternal) continue;
        for (const std::string& name : ast::getReferencedNames(file.ast->body)) {
            if (!entry.localNames.count(name)) continue;
            if (info_[id].localNames.count(name) || info_[id].imports.count(name)) continue;
            entryRenamed_.insert(name);
        }
    }
}

bool Linker::buildRenames(ModuleFile& file) {
    ModuleInfo& mi = info_[file.id];
    for (const auto& name : mi.localNames) mi.renames[name] = canonicalName(file.id, name);
    // The wrapper's `require` is the file's own. An entry's names keep their
    // spelling, and that one would become a global another file could see.
    if (file.commonjs) mi.renames["require"] = canonicalName(file.id, "*requirer*");
    for (const auto& entry : mi.imports) {
        const std::string& local = entry.first;
        const ImportBinding& binding = entry.second;
        if (binding.isNamespace) {
            // The namespace object is this file's own const, so it is renamed
            // like one of its own declarations.
            mi.renames[local] = canonicalName(file.id, local);
            continue;
        }
        uint16_t defModule = 0;
        std::string defLocal;
        if (!resolveExport(binding.module, binding.exportName, binding.span, nullptr, defModule,
                           defLocal)) {
            // An import of a type binds no value; linkTypes bound the type.
            if (exportsType(binding.module, binding.exportName)) continue;
            resolveExport(binding.module, binding.exportName, binding.span, &diags_, defModule,
                          defLocal);
            return false;
        }
        mi.renames[local] = canonicalName(defModule, defLocal);
    }
    // The locals the linker invents for a bare `import('./x')` and for a
    // globbed pattern's table need no entry here: no source can spell them,
    // and the `import()` rewrite (Linker::rewriteDynamicImport) writes their
    // canonical names directly.
    return true;
}

}  // namespace bronze::modules
