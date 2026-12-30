#include "check/prove_js_il_find.h"

#include "abi/bronze_abi.h"
#include "ast/queries.h"
#include "ast/query_walk.h"

namespace bronze::check::js_il_detail {

namespace {

JsFunction jsFunctionOf(const ast::FunctionExpr& fn) {
    return {&fn, fn.name, &fn.params, &fn.body, fn.isAsync, fn.isGenerator, true};
}

class FunctionVisitor final : public ast::detail::IdentVisitor {
public:
    using IdentVisitor::visit;
    explicit FunctionVisitor(FunctionsByText& out) : out_(out) {}

    void mention(const std::string&) override {}
    bool cacheableIdentWalk() const noexcept override { return false; }

    void visit(const ast::FunctionExpr& f) override {
        at(f).classConstructor |= f.kind == ast::FunctionKind::ClassConstructor;
        at(f).found.push_back(jsFunctionOf(f));
        IdentVisitor::visit(f);
    }
    void visit(const ast::FunctionDecl& f) override {
        at(f).found.push_back(js_il_detail::jsFunctionOf(f));
        at(f).found.back().nested = true;
        IdentVisitor::visit(f);
    }
    void visit(const ast::ClassDecl& c) override {
        ofClass(c);
        IdentVisitor::visit(c);
    }
    void visit(const ast::ClassExpr& c) override {
        ofClass(c);
        IdentVisitor::visit(c);
    }

private:
    void ofClass(const ast::Node& c) {
        at(c).classConstructor = true;
        at(c).classes.insert(&c);
    }
    FunctionsByText::Written& at(const ast::Node& n) { return out_.at[{n.span.file, n.span.begin, n.span.end}]; }
    FunctionsByText& out_;
};

class BindingVisitor final : public ast::detail::IdentVisitor {
public:
    using IdentVisitor::visit;
    InnerBindings out;

    void mention(const std::string& name) override { out.mentionsEval |= name == "eval"; }
    bool cacheableIdentWalk() const noexcept override { return false; }

    void bind(const std::string& name) {
        if (!name.empty()) out.names.insert(name);
    }
    void bind(const ast::PatternPtr& pattern) {
        if (!pattern) return;
        for (const auto& n : ast::patternBoundNames(*pattern)) out.names.insert(n);
    }
    void bind(const std::vector<ast::Param>& params) {
        for (const auto& p : params) {
            bind(p.name);
            bind(p.pattern);
        }
    }

    void visit(const ast::FunctionExpr& f) override {
        bind(f.name);
        bind(f.params);
        IdentVisitor::visit(f);
    }
    void visit(const ast::FunctionDecl& f) override {
        bind(f.name);
        bind(f.params);
        IdentVisitor::visit(f);
    }
    void visit(const ast::ClassDecl& c) override {
        bind(c.name);
        IdentVisitor::visit(c);
    }
    void visit(const ast::ClassExpr& c) override {
        bind(c.name);
        IdentVisitor::visit(c);
    }
    void visit(const ast::VarDecl& v) override {
        bind(v.name);
        bind(v.pattern);
        IdentVisitor::visit(v);
    }
    void visit(const ast::ForInStmt& n) override {
        bind(n.name);
        bind(n.pattern);
        IdentVisitor::visit(n);
    }
    void visit(const ast::ForOfStmt& n) override {
        bind(n.name);
        bind(n.pattern);
        IdentVisitor::visit(n);
    }
    void visit(const ast::TryStmt& n) override {
        bind(n.catchName);
        bind(n.catchPattern);
        IdentVisitor::visit(n);
    }
};

}  // namespace

JsFunction jsFunctionOf(const ast::FunctionDecl& decl) {
    return {&decl, decl.name, &decl.params, &decl.body, decl.isAsync, decl.isGenerator, false};
}

FunctionsByText::FunctionsByText(const ast::Module& mod) {
    FunctionVisitor v(*this);
    for (const auto& stmt : mod.body) {
        if (stmt) stmt->accept(v);
    }
}

bool findJsFunction(const ast::Module& mod, const il::Function& ilFn, JsFunction& out, std::string& err, const ast::Node** ofClass,
                    std::vector<JsFunction>* several) {
    return findJsFunction(mod, FunctionsByText(mod), ilFn, out, err, ofClass, several);
}

bool findJsFunction(const ast::Module& mod, const FunctionsByText& all, const il::Function& ilFn,
                    JsFunction& out, std::string& err, const ast::Node** ofClass,
                    std::vector<JsFunction>* several) {
    if (ofClass) *ofClass = nullptr;
    const std::string& shown = ilFn.displayName.empty() ? ilFn.name : ilFn.displayName;
    if (ilFn.sourceEnd == 0) {
        err = "no source text recorded for '" + shown + "'";
        return false;
    }
    if (ilFn.isEntryPoint || (ilFn.descFlags & BRONZE_FN_DESC_TOPLEVEL) != 0) {
        err = "'" + shown + "' is the module's top-level code, not a function";
        return false;
    }
    FunctionsByText::Written at;
    if (const auto written = all.at.find({ilFn.sourceFile, ilFn.sourceBegin, ilFn.sourceEnd}); written != all.at.end()) at = written->second;
    // A decorated class is made in an arrow of the class's own text.
    if (at.classConstructor && (ilFn.descFlags & BRONZE_FN_DESC_CONSTRUCTOR) == 0) {
        std::vector<JsFunction> others;
        for (const JsFunction& f : at.found) {
            const auto* e = dynamic_cast<const ast::FunctionExpr*>(f.node);
            if (e && e->isArrow) others.push_back(f);
        }
        if (!others.empty()) {
            at.found = std::move(others);
            at.classConstructor = false;
        }
    }
    if (at.classConstructor) {
        if (ofClass && at.classes.size() == 1) *ofClass = *at.classes.begin();
        err = "class constructor '" + shown + "' unsupported in JS->IL TV";
        return false;
    }
    // The walk may come to one twice.
    for (size_t i = at.found.size(); i-- > 1;) {
        if (at.found[i].node == at.found[0].node) at.found.erase(at.found.begin() + static_cast<std::ptrdiff_t>(i));
    }
    if (at.found.size() != 1) {
        err = (at.found.empty() ? "no JS function" : "more than one JS function") +
              std::string(" at the source text of '") + shown + "'";
        if (several) *several = std::move(at.found);
        return false;
    }
    out = at.found.front();
    for (const auto& stmt : mod.body) {
        if (stmt.get() == out.node) out.nested = false;
    }
    return true;
}

InnerBindings innerBindings(const ast::Module& mod) {
    BindingVisitor v;
    for (const auto& stmt : mod.body) {
        if (!stmt) continue;
        // A top-level declaration's name is the module's; what its parameters
        // and body bind is not.
        if (const auto* fd = ast::exactAs<const ast::FunctionDecl*>(stmt.get())) {
            v.bind(fd->params);
            v.walkFunctionIdent(fd->params, fd->body);
        } else {
            stmt->accept(v);
        }
    }
    return std::move(v.out);
}

std::unordered_set<std::string> boundIn(const ast::FunctionExpr& fn) {
    BindingVisitor v;
    v.visit(fn);
    return std::move(v.out.names);
}

}  // namespace bronze::check::js_il_detail
