// The linker's half of CommonJS (commonjs.h): what a `require("…")` becomes
// once the file it names is known, and how such a file joins the realm's
// module registry.

#include <map>
#include <string>
#include <vector>

#include "modules/commonjs.h"
#include "ast/ast.h"
#include "modules/graph.h"
#include "modules/link_internal.h"

namespace bronze::modules {

namespace {

ast::ExprPtr identifier(const std::string& name, Span span) {
    auto id = std::make_unique<ast::Ident>();
    id->span = span;
    id->name = name;
    return id;
}

ast::ExprPtr stringLiteral(const std::string& value, Span span) {
    auto lit = std::make_unique<ast::StringLit>();
    lit->span = span;
    lit->value = value;
    return lit;
}

}  // namespace

// The binding a require() of the ES module `target` reads. An external
// module's is the namespace its own unit published.
std::string Linker::requiredNamespaceName(uint16_t target) const {
    const auto& exports = info_[target].exports;
    if (exports.count("default") && !exports.count("__esModule") &&
        !exports.count("module.exports")) {
        return canonicalName(target, "*required*");
    }
    return graph_.modules[target]->isExternal ? canonicalName(target, "#ext")
                                              : moduleNamespaceName(target);
}

// Called with every call of the file's own `require`, and of the two helpers
// its wrapper generates. Any other call, a computed specifier among them, is
// left as written: it reaches the wrapper's function, which looks the
// specifier up among the file's literal ones.
ast::ExprPtr Linker::rewriteRequire(uint16_t id, const std::string& name, ast::Call& call) {
    const bool require = name == "require";
    if (!require && name != "*where*") return nullptr;
    if (call.args.size() != 1) return nullptr;
    const auto* specifier = ast::exactAs<const ast::StringLit*>(call.args[0].get());
    if (!specifier) return nullptr;
    const CommonJsFile& info = *graph_.modules[id]->commonjs;
    const auto found = info.targets.find(specifier->value);
    if (found == info.targets.end()) return nullptr;
    const RequireTarget& target = found->second;

    if (!target.found) {
        auto missing = std::make_unique<ast::Call>();
        missing->span = call.span;
        missing->callee = identifier(canonicalName(id, "*missing*"), call.span);
        missing->args.push_back(std::move(call.args[0]));
        missing->args.push_back(stringLiteral(target.error, call.span));
        return missing;
    }
    if (!require) return stringLiteral(graph_.modules[target.module]->displayName, call.span);

    if (graph_.modules[target.module]->commonjs) {
        auto run = std::make_unique<ast::Call>();
        run->span = call.span;
        run->callee = identifier(canonicalName(target.module, "*require*"), call.span);
        return run;
    }
    auto ns = identifier(requiredNamespaceName(target.module), call.span);
    if (!info_[target.module].exports.count("module.exports")) return ns;
    auto read = std::make_unique<ast::IndexAccess>();
    read->span = call.span;
    read->object = std::move(ns);
    read->index = stringLiteral("module.exports", call.span);
    return read;
}

// The namespaces the file's requires of ES modules read, declared where the
// file stands: after those modules, and before anything that could run it.
//
// One with a default export is read by code compiled from ES modules, which
// asks `__esModule` whether `default` is there; so it gets one, on a view of
// the namespace that is otherwise the same.
bool Linker::declareRequired(uint16_t id, std::vector<ast::StmtPtr>& out) {
    for (const auto& [specifier, target] : graph_.modules[id]->commonjs->targets) {
        if (!target.found || graph_.modules[target.module]->commonjs) continue;
        const bool external = graph_.modules[target.module]->isExternal;
        if (!external && !ensureModuleNamespace(target.module, out)) return false;
        const std::string name = requiredNamespaceName(target.module);
        if (name != canonicalName(target.module, "*required*")) continue;
        if (!requiredDeclared_.insert(target.module).second) continue;
        const std::string placeholder = "bz_req_" + std::to_string(syntheticCounter_++);
        const std::map<std::string, std::string> renames{
            {placeholder, name},
            {placeholder + "_ns", external ? canonicalName(target.module, "#ext")
                                           : moduleNamespaceName(target.module)}};
        const std::string src =
            "const " + placeholder + " = ((ns) => {\n"
            "    const view = Object.create(null);\n"
            "    for (const key of Object.getOwnPropertyNames(ns)) {\n"
            "        Object.defineProperty(view, key, { enumerable: true, get: () => ns[key] });\n"
            "    }\n"
            "    return Object.defineProperty(view, \"__esModule\", { value: true });\n"
            "})(" + placeholder + "_ns);\n";
        if (!emitSynthesized(graph_.modules[target.module]->displayName + " (required namespace)",
                             src, renames, out)) {
            return false;
        }
    }
    return true;
}

// A CommonJS file this unit has not run is published as something that runs
// it when a later unit asks.
bool Linker::synthesizeCommonJsPublish(uint16_t id, std::vector<ast::StmtPtr>& out) {
    const std::string placeholder = "bz_pub_" + std::to_string(syntheticCounter_++);
    const std::map<std::string, std::string> renames{
        {placeholder, canonicalName(id, "*require*")}};
    const std::string& path = graph_.modules[id]->displayName;
    return emitSynthesized(path + " (module registry publish)",
                           "__bronze_module_publish(" + jsStringLiteral(path) +
                               ", { get default() { return " + placeholder + "(); } });\n",
                           renames, out);
}

}  // namespace bronze::modules
