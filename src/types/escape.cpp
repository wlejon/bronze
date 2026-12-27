#include "types/escape.h"

#include "ast/ast.h"
#include "ast/query_walk.h"
#include "types/walk.h"

namespace bronze::types {
namespace {

std::string matchGlobalThisFnExport(const ast::Stmt& stmt) {
    const auto* exprStmt = ast::exactAs<const ast::ExprStmt*>(&stmt);
    if (!exprStmt || !exprStmt->expr) return {};
    const auto* bin = ast::exactAs<const ast::Binary*>(exprStmt->expr.get());
    if (!bin || bin->op != ast::BinaryOp::Assign) return {};
    const auto* member = ast::exactAs<const ast::MemberAccess*>(bin->lhs.get());
    if (!member || member->optional || member->isPrivate || member->property.empty()) return {};
    const auto* base = ast::exactAs<const ast::Ident*>(member->object.get());
    if (!base || base->name != "globalThis") return {};
    const auto* rhs = ast::exactAs<const ast::Ident*>(bin->rhs.get());
    if (!rhs || rhs->name != member->property) return {};
    return member->property;
}

class GlobalExportSafetyScan final : public Walker {
public:
    std::set<std::string> directlyCalled;
    std::set<std::string> globalMemberProps;
    bool globalObjectEscaped = false;

    void visit(const ast::Ident& n) override {
        if (isGlobalObjectName(n.name)) globalObjectEscaped = true;
    }

    void visit(const ast::Call& n) override {
        if (!n.optional) {
            if (const auto* id = ast::exactAs<const ast::Ident*>(n.callee.get())) {
                directlyCalled.insert(id->name);
            }
        }
        Walker::visit(n);
    }

    void visit(const ast::MemberAccess& n) override {
        if (const auto* id = ast::exactAs<const ast::Ident*>(n.object.get())) {
            if (isGlobalObjectName(id->name)) {
                globalMemberProps.insert(n.property);
                return;
            }
        }
        Walker::visit(n);
    }

private:
    static bool isGlobalObjectName(const std::string& name) {
        return name == "globalThis" || name == "window" || name == "self";
    }
};

}  // namespace

std::set<std::string> escapingNames(const ast::Module& module) {
    std::set<std::string> topLevelFns;
    for (const auto& stmt : module.body) {
        if (const auto* fn = ast::exactAs<const ast::FunctionDecl*>(stmt.get())) {
            if (!fn->isExported && !fn->name.empty()) topLevelFns.insert(fn->name);
        }
    }

    GlobalExportSafetyScan safety;
    for (const auto& stmt : module.body) {
        if (!stmt) continue;
        const std::string exported = matchGlobalThisFnExport(*stmt);
        if (!exported.empty() && topLevelFns.count(exported) != 0) continue;
        if (const auto* blk = ast::exactAs<const ast::BlockStmt*>(stmt.get())) {
            for (const auto& sub : blk->stmts) {
                if (!sub) continue;
                const std::string subExp = matchGlobalThisFnExport(*sub);
                if (!subExp.empty() && topLevelFns.count(subExp) != 0) continue;
                sub->accept(safety);
            }
            continue;
        }
        stmt->accept(safety);
    }

    auto isSafeGlobalExport = [&](const ast::Stmt& s) {
        const std::string fn = matchGlobalThisFnExport(s);
        return !fn.empty() && topLevelFns.count(fn) != 0 &&
               safety.directlyCalled.count(fn) != 0 &&
               safety.globalMemberProps.count(fn) == 0 && !safety.globalObjectEscaped;
    };

    // A mention resolves to the module binding only where no scope around it
    // binds the name: `function setup() {} return { setup }` inside a library
    // factory is that factory's own `setup`, not the module's. FreeNameVisitor
    // is the scope walk closures are captured by, so a name it reports free is
    // one that resolves outward, and one it drops is bound on the way.
    ast::detail::FreeNameVisitor w;
    w.skipCalleeNames = true;
    std::set<std::string> escaping;
    for (const auto& stmt : module.body) {
        if (!stmt) continue;
        // A module-level function declaration is the definition of the name,
        // not a reference to it — so its body and parameters are walked
        // directly, bypassing the mention of its own name.
        if (const auto* fn = ast::exactAs<const ast::FunctionDecl*>(stmt.get())) {
            // Unless it is exported. A signature is specialized by joining over
            // every call site, and its licence to do so is "this function has
            // no unknown callers". An exported symbol has one by definition: a
            // caller outside this compilation, which contributed nothing to the
            // join and is free to pass anything. So the name escapes here, in
            // the analysis, rather than being re-tested by every consumer of
            // the result.
            if (fn->isExported) escaping.insert(fn->name);
            w.walkFunction(fn->body, &fn->params);
        } else if (const auto* ex = ast::exactAs<const ast::ExportNamesDecl*>(stmt.get())) {
            if (!ex->hasFrom) {
                for (const auto& spec : ex->specifiers) escaping.insert(spec.local);
            }
        } else if (isSafeGlobalExport(*stmt)) {
            continue;
        } else if (const auto* blk = ast::exactAs<const ast::BlockStmt*>(stmt.get())) {
            for (const auto& sub : blk->stmts) {
                if (sub && !isSafeGlobalExport(*sub)) sub->accept(w);
            }
        } else {
            stmt->accept(w);
        }
    }
    escaping.insert(w.names.begin(), w.names.end());
    return escaping;
}

}  // namespace bronze::types
