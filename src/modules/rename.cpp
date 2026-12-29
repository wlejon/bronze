// The scope-aware renaming walk.
//
// A reference is renamed exactly when it resolves to its file's MODULE scope,
// so the walk carries a stack of shadowing sets and consults it before every
// rewrite. Getting that wrong in the direction of shadowing too little is a
// reference bound to the wrong variable, which produces no diagnostic at all
// — so the two things that could make it happen are removed rather than
// guarded: the shadow set for each scope kind is computed by `ast::queries`,
// the same code lowering resolves names with, and a node kind this walk does
// not recognise is an internal error rather than a subtree left alone.
//
// It is also where every span gets its file id stamped. Most spans arrive
// with one from the lexer, but the parser builds a few piecewise from
// `span.begin = ...` on a default-constructed Span, and one of those rendered
// against the wrong file is a diagnostic pointing at unrelated code.

#include <set>
#include <string>
#include <typeinfo>
#include <vector>

#include "ast/queries.h"
#include "ast/ast.h"
#include "ast/mutate.h"
#include "modules/graph.h"

namespace bronze::modules {

namespace {

class Renamer {
public:
    Renamer(const std::map<std::string, std::string>& renames, uint16_t fileId,
            const std::map<std::string, std::string>& importedBindings, DiagnosticSink& diags,
            const std::map<std::string, ExternalRead>* liveReads,
            const DynamicImportRewrite* dynImports, const ModuleCallRewrite* calls)
        : renames_(renames),
          importedBindings_(importedBindings),
          liveReads_(liveReads),
          dynImports_(dynImports),
          calls_(calls),
          diags_(diags),
          fileId_(fileId) {}

    bool run(std::vector<ast::StmtPtr>& stmts, bool* importWritten) {
        // The module's own top level pushes NO scope: its declarations are
        // exactly what is being renamed.
        stmtList(stmts);
        if (importWritten && importWritten_) *importWritten = true;
        return ok_;
    }

private:
    bool shadowed(const std::string& name) const {
        for (const auto& scope : shadow_) {
            if (scope.count(name)) return true;
        }
        return false;
    }

    void rewrite(std::string& name) {
        if (shadowed(name)) return;
        auto it = renames_.find(name);
        if (it != renames_.end()) name = it->second;
    }

    void fail(const std::type_info& kind) {
        if (!ok_) return;
        ok_ = false;
        diags_.error(Span{},
                     std::string("internal error: the module linker cannot rename inside a ") +
                         kind.name() + " node");
    }

    // ---- scopes ----------------------------------------------------------

    void stmtList(std::vector<ast::StmtPtr>& list) {
        for (auto& s : list) {
            if (s) stmt(*s);
        }
    }

    // A statement list that IS a scope: a block, a loop body, an arm of an
    // `if`. Its own lexical declarations shadow the module's.
    void blockList(std::vector<ast::StmtPtr>& list) {
        std::set<std::string> scope;
        for (const auto& name : ast::getScopeDeclarations(list)) scope.insert(name);
        shadow_.push_back(std::move(scope));
        stmtList(list);
        shadow_.pop_back();
    }

    // A function's scope: its parameters, its own lexical declarations, and
    // every `var` hoisted to it from anywhere below. `ownName` is a named
    // function expression's own binding, which is visible inside its body and
    // nowhere else.
    void functionBody(std::vector<ast::Param>& params, std::vector<ast::StmtPtr>& body,
                      const std::string& ownName) {
        std::set<std::string> scope;
        if (!ownName.empty()) scope.insert(ownName);
        for (const auto& p : params) {
            if (p.pattern) {
                for (const auto& n : ast::patternBoundNames(*p.pattern)) scope.insert(n);
            } else {
                scope.insert(p.name);
            }
        }
        for (const auto& n : ast::getScopeDeclarations(body)) scope.insert(n);
        for (const auto& n : ast::getHoistedVarDeclarations(body)) scope.insert(n);
        shadow_.push_back(std::move(scope));
        for (auto& p : params) {
            if (p.defaultValue) slot(p.defaultValue);
            if (p.pattern) pattern(*p.pattern);
            p.span.file = fileId_;
        }
        stmtList(body);
        shadow_.pop_back();
    }

    // A pattern's targets are renamed like any other name — shadowing decides,
    // and it decides correctly for both uses: in a DECLARATION the enclosing
    // scope has already pushed the names it binds, and in a destructuring
    // ASSIGNMENT it has not, because they are references to bindings that
    // already exist.
    //
    // A MEMBER target (`({ a: obj[k] } = src)`, `[o.x, ...o.rest] = arr`) is
    // an ordinary expression: its object and computed key are references like
    // any other, an imported `obj` among them. It is a property write, not a
    // write to the binding, so nothing here refuses it.
    void pattern(ast::BindingPattern& p) {
        p.span.file = fileId_;
        for (auto& elem : p.elements) {
            elem.span.file = fileId_;
            if (!elem.name.empty()) rewrite(elem.name);
            if (elem.target) slot(elem.target);
            if (elem.keyExpr) slot(elem.keyExpr);
            if (elem.defaultValue) slot(elem.defaultValue);
            if (elem.pattern) pattern(*elem.pattern);
        }
    }

    // ---- statements -------------------------------------------------------

    void stmt(ast::Stmt& s) {
        if (!ok_) return;
        s.span.file = fileId_;

        if (auto* blk = ast::nodeAs<ast::BlockStmt*>(&s)) {
            blockList(blk->stmts);
        } else if (auto* vd = ast::nodeAs<ast::VarDecl*>(&s)) {
            const std::string oldName = vd->name;
            if (vd->pattern) {
                pattern(*vd->pattern);
            } else {
                rewrite(vd->name);
            }
            if (vd->init) {
                if (!vd->pattern && vd->name != oldName) {
                    if (auto* ce = ast::nodeAs<ast::ClassExpr*>(vd->init.get());
                        ce && ce->name == oldName) {
                        ce->name = vd->name;
                        const std::string oldPrefix = oldName + ".";
                        for (auto& m : ce->methods) {
                            if (m.fn && m.fn->name.rfind(oldPrefix, 0) == 0) {
                                m.fn->name = vd->name + "." + m.fn->name.substr(oldPrefix.size());
                            }
                        }
                    }
                }
                slot(vd->init);
            }
        } else if (auto* ret = ast::nodeAs<ast::ReturnStmt*>(&s)) {
            if (ret->value) slot(ret->value);
        } else if (auto* es = ast::nodeAs<ast::ExprStmt*>(&s)) {
            slot(es->expr);
        } else if (auto* ifs = ast::nodeAs<ast::IfStmt*>(&s)) {
            slot(ifs->condition);
            blockList(ifs->thenBody);
            blockList(ifs->elseBody);
        } else if (auto* wh = ast::nodeAs<ast::WhileStmt*>(&s)) {
            slot(wh->condition);
            blockList(wh->body);
        } else if (auto* dw = ast::nodeAs<ast::DoWhileStmt*>(&s)) {
            blockList(dw->body);
            slot(dw->condition);
        } else if (auto* fs = ast::nodeAs<ast::ForStmt*>(&s)) {
            // The header's bindings belong to the loop and are visible to the
            // condition, the update and the body — which is exactly why
 // `ForStmt::init` is a list and not a block.
            std::set<std::string> scope;
            for (const auto& name : ast::getScopeDeclarations(fs->init)) scope.insert(name);
            shadow_.push_back(std::move(scope));
            stmtList(fs->init);
            if (fs->condition) slot(fs->condition);
            if (fs->update) slot(fs->update);
            blockList(fs->body);
            shadow_.pop_back();
        } else if (auto* fi = ast::nodeAs<ast::ForInStmt*>(&s)) {
            slot(fi->object);
            iterationHead(fi->name, fi->pattern.get(), fi->isConst || fi->isLet || fi->isVar, fi->body);
        } else if (auto* fo = ast::nodeAs<ast::ForOfStmt*>(&s)) {
            slot(fo->iterable);
            iterationHead(fo->name, fo->pattern.get(), fo->isConst || fo->isLet || fo->isVar, fo->body);
        } else if (auto* sw = ast::nodeAs<ast::SwitchStmt*>(&s)) {
            slot(sw->discriminant);
            // The whole switch body is one block scope (ECMA-262 14.12), so a
            // `let` in one clause shadows for every clause.
            std::set<std::string> scope;
            for (const auto& c : sw->cases) {
                for (const auto& name : ast::getScopeDeclarations(c.body)) scope.insert(name);
            }
            shadow_.push_back(std::move(scope));
            for (auto& c : sw->cases) {
                c.span.file = fileId_;
                if (c.test) slot(c.test);
                stmtList(c.body);
            }
            shadow_.pop_back();
        } else if (auto* lab = ast::nodeAs<ast::LabeledStmt*>(&s)) {
            // A label binds nothing; it names a jump target (ECMA-262 14.13).
            if (lab->body) stmt(*lab->body);
        } else if (auto* tr = ast::nodeAs<ast::TryStmt*>(&s)) {
            blockList(tr->body);
            std::set<std::string> scope;
            if (tr->hasCatchParam) {
                if (tr->catchPattern) {
                    for (const auto& b : ast::patternBoundNames(*tr->catchPattern)) scope.insert(b);
                } else {
                    scope.insert(tr->catchName);
                }
            }
            for (const auto& name : ast::getScopeDeclarations(tr->catchBody)) scope.insert(name);
            shadow_.push_back(std::move(scope));
            if (tr->catchPattern) pattern(*tr->catchPattern);
            stmtList(tr->catchBody);
            shadow_.pop_back();
            blockList(tr->finallyBody);
        } else if (auto* th = ast::nodeAs<ast::ThrowStmt*>(&s)) {
            slot(th->value);
        } else if (auto* cd = ast::nodeAs<ast::ClassDecl*>(&s)) {
            const std::string oldName = cd->name;
            rewrite(cd->name);
            if (cd->superClass) slot(cd->superClass);
            else rewrite(cd->superName);
            // The IL symbol of every method was built by the parser as
            // `<class>.<member>`, so it has to move with the class name or two
            // files' `Point.dot` would be one symbol. Rewriting the prefix
            // rather than rebuilding the name keeps the accessor spelling
            // (`Foo.get x`) the parser chose.
            if (cd->name != oldName) {
                const std::string oldPrefix = oldName + ".";
                for (auto& m : cd->methods) {
                    if (m.fn && m.fn->name.rfind(oldPrefix, 0) == 0) {
                        m.fn->name = cd->name + "." + m.fn->name.substr(oldPrefix.size());
                    }
                }
            }
            for (auto& m : cd->methods) {
                // The computed member name is an expression of this file's
                // module scope, so the names in it move with everything else.
                if (m.keyExpr) slot(m.keyExpr);
                if (m.init) slot(m.init);
                if (!m.fn) continue;
                m.fn->span.file = fileId_;
                functionBody(m.fn->params, m.fn->body, std::string());
            }
        } else if (auto* fd = ast::nodeAs<ast::FunctionDecl*>(&s)) {
            rewrite(fd->name);
            functionBody(fd->params, fd->body, std::string());
        } else if (ast::nodeAs<ast::BreakStmt*>(&s) || ast::nodeAs<ast::ContinueStmt*>(&s) ||
                   ast::nodeAs<ast::DebuggerStmt*>(&s)) {
            // A label is a jump target, not a binding (ECMA-262 14.13), and
            // neither statement has any other child.
        } else if (ast::nodeAs<ast::ImportDecl*>(&s) ||
                   ast::nodeAs<ast::ExportNamesDecl*>(&s)) {
            // Erased by the merge; they name no binding that survives.
        } else {
            fail(typeid(s));
        }
    }

    // `for (const x of it)` and `for (x of it)` differ in one way that
    // matters here: with a declaration keyword the head BINDS `x`, and
    // without one it ASSIGNS to a binding that already exists — which is a
    // reference, and must be renamed.
    void iterationHead(std::string& name, ast::BindingPattern* pat, bool declares,
                       std::vector<ast::StmtPtr>& body) {
        std::set<std::string> scope;
        if (declares) {
            if (pat) {
                for (const auto& b : ast::patternBoundNames(*pat)) scope.insert(b);
            } else {
                scope.insert(name);
            }
        } else {
            // No declaration keyword: the head ASSIGNS on every iteration.
            if (pat) redirectImportWrites(*pat);
            if (writesImport(name, Span{})) name = kImportWritten;
            else if (!name.empty()) rewrite(name);
        }
        shadow_.push_back(std::move(scope));
        if (pat) pattern(*pat);
        blockList(body);
        shadow_.pop_back();
    }

    // ---- expressions ------------------------------------------------------

    // An expression in the tree, by the owning pointer so that it can be
    // REPLACED: after the rename, a reference to an external module's export
    // becomes a read through that module's published namespace (graph.h
    // `ExternalRead`), which is a different node and not a different name.
    // Canonical names contain a `.`, so no source binding can shadow one and
    // no scope question arises — the rename already answered it.
    //
    // As a CALLEE the read is `(0, ns["f"])`: `ns["f"](...)` would be a method
    // call with `this` the namespace, and calling an import binding passes
    // undefined.
    //
    // An `import()` of a module the graph holds is replaced here too (graph.h
    // `DynamicImportRewrite`), after its specifier has been walked.
    void slot(ast::ExprPtr& p, bool callee = false) {
        if (!p) return;
        if (!importedBindings_.empty()) redirectImportWrite(p);
        if (calls_) {
            if (auto* call = ast::nodeAs<ast::Call*>(p.get())) {
                const auto* name = ast::exactAs<const ast::Ident*>(call->callee.get());
                if (name && !shadowed(name->name)) {
                    const std::string written = name->name;
                    expr(*p);
                    if (!ok_) return;
                    if (auto replacement = (*calls_)(written, *call)) p = std::move(replacement);
                    return;
                }
            }
        }
        expr(*p);
        if (!ok_) return;
        if (dynImports_) {
            if (auto* di = ast::nodeAs<ast::DynamicImportExpr*>(p.get())) {
                if (auto replacement = (*dynImports_)(*di)) p = std::move(replacement);
                return;
            }
        }
        if (!liveReads_) return;
        const auto* id = ast::exactAs<const ast::Ident*>(p.get());
        if (!id) return;
        auto it = liveReads_->find(id->name);
        if (it == liveReads_->end()) return;
        const Span span = p->span;

        auto ns = std::make_unique<ast::Ident>();
        ns->span = span;
        ns->name = it->second.ns;
        auto key = std::make_unique<ast::StringLit>();
        key->span = span;
        key->value = it->second.exportName;
        auto read = std::make_unique<ast::IndexAccess>();
        read->span = span;
        read->object = std::move(ns);
        read->index = std::move(key);
        if (!callee) {
            p = std::move(read);
            return;
        }
        auto zero = std::make_unique<ast::NumberLit>();
        zero->span = span;
        auto seq = std::make_unique<ast::Binary>();
        seq->span = span;
        seq->op = ast::BinaryOp::Comma;
        seq->lhs = std::move(zero);
        seq->rhs = std::move(read);
        p = std::move(seq);
    }

    void expr(ast::Expr& e) {
        if (!ok_) return;
        e.span.file = fileId_;

        if (auto* id = ast::nodeAs<ast::Ident*>(&e)) {
            rewrite(id->name);
        } else if (ast::nodeAs<ast::NumberLit*>(&e) || ast::nodeAs<ast::BigIntLit*>(&e) ||
                   ast::nodeAs<ast::StringLit*>(&e) ||
                   ast::nodeAs<ast::BoolLit*>(&e) || ast::nodeAs<ast::NullLit*>(&e) ||
                   ast::nodeAs<ast::UndefinedLit*>(&e) || ast::nodeAs<ast::ThisExpr*>(&e) ||
                   ast::nodeAs<ast::RegExpLit*>(&e)) {
            // Nothing below them names anything.
        } else if (auto* tpl = ast::nodeAs<ast::TemplateLit*>(&e)) {
            for (auto& sub : tpl->exprs) slot(sub);
        } else if (auto* un = ast::nodeAs<ast::Unary*>(&e)) {
            slot(un->operand);
        } else if (auto* bin = ast::nodeAs<ast::Binary*>(&e)) {
            slot(bin->lhs);
            slot(bin->rhs);
        } else if (auto* ter = ast::nodeAs<ast::Ternary*>(&e)) {
            slot(ter->condition);
            slot(ter->thenExpr);
            slot(ter->elseExpr);
        } else if (auto* mem = ast::nodeAs<ast::MemberAccess*>(&e)) {
            slot(mem->object);  // `property` is a key, never a binding
        } else if (auto* idx = ast::nodeAs<ast::IndexAccess*>(&e)) {
            slot(idx->object);
            slot(idx->index);
        } else if (auto* call = ast::nodeAs<ast::Call*>(&e)) {
            slot(call->callee, /*callee=*/true);
            for (auto& arg : call->args) slot(arg);
        } else if (auto* nw = ast::nodeAs<ast::NewExpr*>(&e)) {
            // The callee is an expression, so it recurses like any other one.
            // A bare name still lands on the `Ident` branch above and is
            // renamed there; what recursion adds is the base of
            // `new imported.Ctor()`, which `rewrite` on a string could not
            // have reached and which would otherwise have bound to whatever
            // the importing file happened to call `imported`.
            slot(nw->callee);
            for (auto& arg : nw->args) slot(arg);
        } else if (auto* sc = ast::nodeAs<ast::SuperCall*>(&e)) {
            rewrite(sc->homeBinding);
            for (auto& arg : sc->args) slot(arg);
        } else if (auto* sm = ast::nodeAs<ast::SuperMember*>(&e)) {
            rewrite(sm->homeBinding);
            if (sm->propertyExpr) slot(sm->propertyExpr);
        } else if (auto* spr = ast::nodeAs<ast::SpreadElement*>(&e)) {
            slot(spr->argument);
        } else if (auto* y = ast::nodeAs<ast::YieldExpr*>(&e)) {
            // The operand is ordinary code of this module; the value the node
            // produces comes from a caller and names nothing.
            slot(y->argument);
        } else if (auto* di = ast::nodeAs<ast::DynamicImportExpr*>(&e)) {
            if (di->specifier) slot(di->specifier);
            if (di->options) slot(di->options);
        } else if (auto* da = ast::nodeAs<ast::DestructuringAssign*>(&e)) {
            // Every element of this pattern is an assignment TARGET: it
            // declares nothing.
            redirectImportWrites(*da->pattern);
            pattern(*da->pattern);
            slot(da->value);
        } else if (auto* obj = ast::nodeAs<ast::ObjectLit*>(&e)) {
            for (auto& prop : obj->props) {
                if (prop.keyExpr) slot(prop.keyExpr);
                if (prop.value) slot(prop.value);
            }
        } else if (auto* arr = ast::nodeAs<ast::ArrayLit*>(&e)) {
            for (auto& elem : arr->elements) {
                if (elem) slot(elem);
            }
        } else if (auto* fe = ast::nodeAs<ast::FunctionExpr*>(&e)) {
            // A named function expression's name is a binding visible only
            // inside its own body. The synthetic names the parser gives class
            // and object methods land here too and are harmless: they contain
            // a `.` or a space, so no reference can ever spell one.
            functionBody(fe->params, fe->body, fe->isArrow ? std::string() : fe->name);
        } else if (auto* ce = ast::nodeAs<ast::ClassExpr*>(&e)) {
            if (ce->superClass) slot(ce->superClass);
            else rewrite(ce->superName);
            for (auto& m : ce->methods) {
                if (m.keyExpr) slot(m.keyExpr);
                if (m.init) slot(m.init);
                if (!m.fn) continue;
                m.fn->span.file = fileId_;
                functionBody(m.fn->params, m.fn->body, std::string());
            }
        } else if (auto* tt = ast::nodeAs<ast::TaggedTemplate*>(&e)) {
            slot(tt->tag, /*callee=*/true);
            for (auto& exp : tt->templateLit->exprs) slot(exp);
        } else if (ast::nodeAs<ast::NewTargetExpr*>(&e)) {
            // new.target carries no identifier bindings
        } else if (ast::nodeAs<ast::ImportMetaExpr*>(&e)) {
            // import.meta carries no identifier bindings either; what it means
            // is decided from the file id this pass is about to stamp on it.
        } else {
            fail(typeid(e));
        }
    }

    // An assignment to an IMPORT BINDING. 16.2.1.6.1 CreateImportBinding makes
    // one an immutable indirect binding, and the rename has made the local
    // literally the exporting module's slot, so the write is redirected to
    // `kImportWritten`, a constant the linker declares: everything the
    // assignment evaluates is evaluated, and the store is the TypeError a write
    // to any constant is (9.1.1.1.5 step 9).
    //
    // `ns.z = 5` is a write to a PROPERTY, not to the binding `ns`, and is the
    // namespace's own [[Set]] to refuse (10.4.6.9).
    bool writesImport(const std::string& name, Span span) {
        if (name.empty() || shadowed(name)) return false;
        auto it = importedBindings_.find(name);
        if (it == importedBindings_.end()) return false;
        diags_.warning(span, "assigning to '" + name + "' will throw: it is an import of " + it->second +
                                 ", and only the module that declares a binding can assign it");
        importWritten_ = true;
        return true;
    }

    static ast::ExprPtr importWrittenIdent(Span span) {
        auto id = std::make_unique<ast::Ident>();
        id->span = span;
        id->name = kImportWritten;
        return id;
    }

    static ast::ExprPtr binary(ast::BinaryOp op, ast::ExprPtr lhs, ast::ExprPtr rhs, Span span) {
        auto node = std::make_unique<ast::Binary>();
        node->span = span;
        node->op = op;
        node->lhs = std::move(lhs);
        node->rhs = std::move(rhs);
        return node;
    }

    // `x = v`, `x += v`, `x ||= v` and `x++` of an import `x`, as the same
    // evaluation with its store made to `kImportWritten`: `k = v`, `k = x + v`,
    // `x || (k = v)` and `k = x - 1`.
    void redirectImportWrite(ast::ExprPtr& p) {
        const Span span = p->span;
        if (auto* un = ast::nodeAs<ast::Unary*>(p.get())) {
            if (un->op != ast::UnaryOp::PreInc && un->op != ast::UnaryOp::PreDec &&
                un->op != ast::UnaryOp::PostInc && un->op != ast::UnaryOp::PostDec) {
                return;
            }
            const auto* target = ast::exactAs<const ast::Ident*>(un->operand.get());
            if (!target || !writesImport(target->name, span)) return;
            auto one = std::make_unique<ast::NumberLit>();
            one->span = span;
            one->value = 1;
            p = binary(ast::BinaryOp::Assign, importWrittenIdent(span),
                       binary(ast::BinaryOp::Sub, std::move(un->operand), std::move(one), span), span);
            return;
        }
        auto* bin = ast::nodeAs<ast::Binary*>(p.get());
        if (!bin || !ast::isAssignOp(bin->op)) return;
        const auto* target = ast::exactAs<const ast::Ident*>(bin->lhs.get());
        if (!target || !writesImport(target->name, span)) return;
        if (bin->op == ast::BinaryOp::Assign) {
            bin->lhs = importWrittenIdent(span);
            return;
        }
        const ast::BinaryOp base = ast::compoundAssignBase(bin->op);
        const bool logical = base == ast::BinaryOp::LogicalAnd || base == ast::BinaryOp::LogicalOr ||
                             base == ast::BinaryOp::NullishCoalescing;
        if (logical) {
            bin->rhs = binary(ast::BinaryOp::Assign, importWrittenIdent(span), std::move(bin->rhs), span);
            bin->op = base;
            return;
        }
        p = binary(ast::BinaryOp::Assign, importWrittenIdent(span),
                   binary(base, std::move(bin->lhs), std::move(bin->rhs), span), span);
    }

    // The names a destructuring TARGET writes, of a pattern and those in it.
    void redirectImportWrites(ast::BindingPattern& pat) {
        for (auto& elem : pat.elements) {
            if (writesImport(elem.name, pat.span)) elem.name = kImportWritten;
            if (elem.pattern) redirectImportWrites(*elem.pattern);
        }
    }

    const std::map<std::string, std::string>& renames_;
    const std::map<std::string, std::string>& importedBindings_;
    const std::map<std::string, ExternalRead>* liveReads_ = nullptr;
    const DynamicImportRewrite* dynImports_ = nullptr;
    const ModuleCallRewrite* calls_ = nullptr;
    DiagnosticSink& diags_;
    uint16_t fileId_ = 0;
    bool ok_ = true;
    bool importWritten_ = false;
    std::vector<std::set<std::string>> shadow_;
};

}  // namespace

bool renameModuleScope(std::vector<ast::StmtPtr>& stmts,
                       const std::map<std::string, std::string>& renames, uint16_t fileId,
                       const std::map<std::string, std::string>& importedBindings,
                       DiagnosticSink& diags,
                       const std::map<std::string, ExternalRead>* liveReads,
                       const DynamicImportRewrite* dynImports,
                       const ModuleCallRewrite* calls, bool* importWritten) {
    return Renamer(renames, fileId, importedBindings, diags, liveReads, dynImports, calls)
        .run(stmts, importWritten);
}

}  // namespace bronze::modules
