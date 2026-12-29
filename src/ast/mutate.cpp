#include "ast/mutate.h"

namespace bronze::ast {

void Mutator::expr(ExprPtr& e) {
    if (e) children(*e);
}

void Mutator::stmt(StmtPtr& s) {
    if (s) children(*s);
}

void Mutator::list(std::vector<StmtPtr>& stmts) {
    for (StmtPtr& s : stmts) stmt(s);
}

void Mutator::function(FunctionExpr& fn) {
    params(fn.params);
    list(fn.body);
}

void Mutator::function(FunctionDecl& fn) {
    params(fn.params);
    list(fn.body);
}

void Mutator::element(PatternElement& element) {
    expr(element.keyExpr);
    expr(element.target);
    expr(element.defaultValue);
    if (element.pattern) pattern(*element.pattern);
}

void Mutator::pattern(BindingPattern& pattern) {
    for (PatternElement& e : pattern.elements) element(e);
}

void Mutator::params(std::vector<Param>& params) {
    for (Param& p : params) {
        expr(p.defaultValue);
        if (p.pattern) pattern(*p.pattern);
    }
}

void Mutator::children(ClassMethod& method) {
    expr(method.keyExpr);
    expr(method.init);
    if (method.fn) function(*method.fn);
}

void Mutator::children(Expr& e) {
    if (auto* spread = nodeAs<SpreadElement*>(&e)) {
        expr(spread->argument);
    } else if (auto* tpl = nodeAs<TemplateLit*>(&e)) {
        for (ExprPtr& part : tpl->exprs) expr(part);
    } else if (auto* tagged = nodeAs<TaggedTemplate*>(&e)) {
        expr(tagged->tag);
        if (tagged->templateLit) {
            for (ExprPtr& part : tagged->templateLit->exprs) expr(part);
        }
    } else if (auto* unary = nodeAs<Unary*>(&e)) {
        expr(unary->operand);
    } else if (auto* binary = nodeAs<Binary*>(&e)) {
        expr(binary->lhs);
        expr(binary->rhs);
    } else if (auto* ternary = nodeAs<Ternary*>(&e)) {
        expr(ternary->condition);
        expr(ternary->thenExpr);
        expr(ternary->elseExpr);
    } else if (auto* member = nodeAs<MemberAccess*>(&e)) {
        expr(member->object);
    } else if (auto* index = nodeAs<IndexAccess*>(&e)) {
        expr(index->object);
        expr(index->index);
    } else if (auto* call = nodeAs<Call*>(&e)) {
        expr(call->callee);
        for (ExprPtr& arg : call->args) expr(arg);
    } else if (auto* construct = nodeAs<NewExpr*>(&e)) {
        expr(construct->callee);
        for (ExprPtr& arg : construct->args) expr(arg);
    } else if (auto* superCall = nodeAs<SuperCall*>(&e)) {
        for (ExprPtr& arg : superCall->args) expr(arg);
    } else if (auto* superMember = nodeAs<SuperMember*>(&e)) {
        expr(superMember->propertyExpr);
    } else if (auto* yield = nodeAs<YieldExpr*>(&e)) {
        expr(yield->argument);
    } else if (auto* destructure = nodeAs<DestructuringAssign*>(&e)) {
        expr(destructure->value);
        if (destructure->pattern) pattern(*destructure->pattern);
    } else if (auto* dynamicImport = nodeAs<DynamicImportExpr*>(&e)) {
        expr(dynamicImport->specifier);
        expr(dynamicImport->options);
    } else if (auto* object = nodeAs<ObjectLit*>(&e)) {
        for (ObjectProp& prop : object->props) {
            expr(prop.keyExpr);
            expr(prop.value);
        }
    } else if (auto* array = nodeAs<ArrayLit*>(&e)) {
        for (ExprPtr& element : array->elements) expr(element);
    } else if (auto* fn = nodeAs<FunctionExpr*>(&e)) {
        function(*fn);
    } else if (auto* cls = nodeAs<ClassExpr*>(&e)) {
        expr(cls->superClass);
        for (ClassMethod& method : cls->methods) children(method);
    }
}

void Mutator::children(Stmt& s) {
    if (auto* block = nodeAs<BlockStmt*>(&s)) {
        list(block->stmts);
    } else if (auto* decl = nodeAs<VarDecl*>(&s)) {
        expr(decl->init);
        if (decl->pattern) pattern(*decl->pattern);
    } else if (auto* ret = nodeAs<ReturnStmt*>(&s)) {
        expr(ret->value);
    } else if (auto* statement = nodeAs<ExprStmt*>(&s)) {
        expr(statement->expr);
    } else if (auto* branch = nodeAs<IfStmt*>(&s)) {
        expr(branch->condition);
        list(branch->thenBody);
        list(branch->elseBody);
    } else if (auto* loop = nodeAs<WhileStmt*>(&s)) {
        expr(loop->condition);
        list(loop->body);
    } else if (auto* doLoop = nodeAs<DoWhileStmt*>(&s)) {
        list(doLoop->body);
        expr(doLoop->condition);
    } else if (auto* forLoop = nodeAs<ForStmt*>(&s)) {
        list(forLoop->init);
        expr(forLoop->condition);
        expr(forLoop->update);
        list(forLoop->body);
    } else if (auto* sw = nodeAs<SwitchStmt*>(&s)) {
        expr(sw->discriminant);
        for (SwitchCase& clause : sw->cases) {
            expr(clause.test);
            list(clause.body);
        }
    } else if (auto* forIn = nodeAs<ForInStmt*>(&s)) {
        expr(forIn->object);
        if (forIn->pattern) pattern(*forIn->pattern);
        list(forIn->body);
    } else if (auto* forOf = nodeAs<ForOfStmt*>(&s)) {
        expr(forOf->iterable);
        if (forOf->pattern) pattern(*forOf->pattern);
        list(forOf->body);
    } else if (auto* labeled = nodeAs<LabeledStmt*>(&s)) {
        stmt(labeled->body);
    } else if (auto* attempt = nodeAs<TryStmt*>(&s)) {
        list(attempt->body);
        if (attempt->catchPattern) pattern(*attempt->catchPattern);
        list(attempt->catchBody);
        list(attempt->finallyBody);
    } else if (auto* raise = nodeAs<ThrowStmt*>(&s)) {
        expr(raise->value);
    } else if (auto* cls = nodeAs<ClassDecl*>(&s)) {
        expr(cls->superClass);
        for (ClassMethod& method : cls->methods) children(method);
    } else if (auto* fn = nodeAs<FunctionDecl*>(&s)) {
        function(*fn);
    }
}

}  // namespace bronze::ast
