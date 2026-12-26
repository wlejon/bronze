// Statement walking and loop fixpoint for flow analysis; split from flow.cpp.

#include "types/flow.h"

#include <optional>
#include <utility>

#include "ast/assigned.h"
#include "ast/queries.h"
#include "types/flow_analyzer.h"
#include "types/math_builtins.h"

namespace bronze::types {
namespace {

const char* statementLabel(const ast::Stmt& s) {
    if (const auto* v = ast::exactAs<const ast::VarDecl*>(&s)) {
        return v->isConst ? "const" : v->isVar ? "var" : "let";
    }
    if (ast::exactAs<const ast::ReturnStmt*>(&s)) return "return";
    if (ast::exactAs<const ast::ExprStmt*>(&s)) return "expr";
    if (ast::exactAs<const ast::IfStmt*>(&s)) return "if";
    if (ast::exactAs<const ast::WhileStmt*>(&s)) return "while";
    if (ast::exactAs<const ast::DoWhileStmt*>(&s)) return "do-while";
    if (ast::exactAs<const ast::ForStmt*>(&s)) return "for";
    if (ast::exactAs<const ast::BlockStmt*>(&s)) return "block";
    if (ast::exactAs<const ast::BreakStmt*>(&s)) return "break";
    if (ast::exactAs<const ast::ContinueStmt*>(&s)) return "continue";
    if (ast::exactAs<const ast::DebuggerStmt*>(&s)) return "debugger";
    if (ast::exactAs<const ast::SwitchStmt*>(&s)) return "switch";
    if (ast::exactAs<const ast::ForInStmt*>(&s)) return "for-in";
    if (ast::exactAs<const ast::ForOfStmt*>(&s)) return "for-of";
    if (ast::exactAs<const ast::LabeledStmt*>(&s)) return "label";
    if (ast::exactAs<const ast::TryStmt*>(&s)) return "try";
    if (ast::exactAs<const ast::ThrowStmt*>(&s)) return "throw";
    if (ast::exactAs<const ast::FunctionDecl*>(&s)) return "function";
    if (ast::exactAs<const ast::ClassDecl*>(&s)) return "class";
    return nullptr;
}


}  // namespace

// ---- statements --------------------------------------------------------

// An export clause names bindings and evaluates nothing (ECMA-262 16.2.3), so
// it is not a statement of the list at all — it is skipped BEFORE the index is
// taken, or the statement after it would be numbered as though something ran.
// The linker deletes these before a real build reaches inference; a test that
// parses and infers one file directly still meets them.
static bool isExportClause(const ast::Stmt& s) {
    return ast::exactAs<const ast::ExportNamesDecl*>(&s) != nullptr;
}

void FlowAnalyzer::seedHoistedVars(const std::vector<const ast::Stmt*>& body) {
    for (const auto& name : mod_.syntax.hoistedVars(body)) {
        // A parameter of the same name IS the binding (10.2.11 step 27.e
        // copies its value), and seedParams has already typed it. A captured
        // name is one cell for the whole function, which `lookup` finds
        // without a declaration.
        if (scope_.env.count(name) != 0 || scope_.isCell(name)) continue;
        if (scope_.moduleTopLevel && !record_ && !mod_.auditSettled &&
            mod_.lazyModuleVars.count(name) != 0 && mod_.reachedModuleVars.count(name) == 0) {
            continue;
        }
        scope_.env[name] = Type::undefined();
    }
}

template <typename List>
void FlowAnalyzer::hoistFunctionDecls(const List& stmts) {
    for (const auto& s : stmts) {
        if (!s) continue;
        if (const auto* fd = ast::exactAs<const ast::FunctionDecl*>(&*s)) {
            if (!scope_.isCell(fd->name)) {
                scope_.env[fd->name] = Type::function();
            }
        }
    }
}

void FlowAnalyzer::stmtList(const std::vector<ast::StmtPtr>& stmts, uint32_t depth) {
    hoistFunctionDecls(stmts);
    uint32_t index = 0;
    for (const auto& s : stmts) {
        if (s && !isExportClause(*s)) stmt(*s, index++, depth);
    }
}
void FlowAnalyzer::stmtList(const std::vector<const ast::Stmt*>& stmts, uint32_t depth) {
    hoistFunctionDecls(stmts);
    uint32_t index = 0;
    for (const auto* s : stmts) {
        if (s && !isExportClause(*s)) stmt(*s, index++, depth);
    }
}

void FlowAnalyzer::stmt(const ast::Stmt& s, uint32_t index, uint32_t depth) {
    const char* label = statementLabel(s);
    if (label == nullptr) {
        fail(s.span, "saw an unknown statement node kind");
        return;
    }
    // Only a recording walk reports what the statement changed; a probe walk
    // would copy the environment at every statement for nothing.
    const size_t slot = pushStmt(label, index, depth);
    if (slot == kNoSlot) {
        dispatch(s, depth);
        return;
    }
    const Env before = visible();
    dispatch(s, depth);
    closeStmt(slot, before);
}

void FlowAnalyzer::dispatch(const ast::Stmt& s, uint32_t depth) {
    if (const auto* v = ast::exactAs<const ast::VarDecl*>(&s)) {
        // A `let` with no initialiser holds `undefined` at this point, not
        // "number or undefined": the flow analysis is what turns a later single
        // assignment into a precise type, which is why the lattice does not
        // need a union.
        //
        // Annotations are deliberately not consulted. Seeding from one would
        // let it widen what bronze believes, and an untrusted hint makes an
        // annotation something that can only agree with a proof or be
        // discarded. Landing that (with its warnings) is step 5. A
        // destructuring declaration binds names whose values come out of a read
        // this pass does not model, so each is dynamic; the initialiser is
        // still walked, for its effects on call sites.
        if (v->pattern) {
            expr(*v->init);
            declarePattern(*v->pattern);
            return;
        }
        // `var x;` evaluates to nothing (14.3.2.1): a value written before it
        // in this function stays, as lowering keeps it (lowerVarDecl).
        if (v->isVar && !v->init && !scope_.isCell(v->name) && scope_.env.count(v->name) != 0) {
            return;
        }
        if (scope_.moduleTopLevel && mod_.lazyModuleVars.count(v->name) != 0) {
            if (!record_ && !mod_.auditSettled && mod_.reachedModuleVars.count(v->name) == 0) {
                if (InferMemo* memo = mod_.rec()) {
                    memo->noteBinding(v->name, false, Type::never());
                }
                return;
            }
            if (mod_.walkedModuleVars.insert(v->name).second) {
                ++mod_.persistentWrites;
            }
        }
        const auto* maInit =
            (v->isConst && v->init != nullptr) ? ast::exactAs<const ast::MemberAccess*>(v->init.get()) : nullptr;
        const bool suppressSetter = maInit != nullptr && !maInit->optional && !maInit->isPrivate &&
                                    !maInit->property.empty() && !scope_.isCell(v->name);
        const bool savedSuppress = suppressObjectLitSetterReach_;
        if (suppressSetter) suppressObjectLitSetterReach_ = true;
        const Type initT = v->init ? expr(*v->init) : Type::undefined();
        suppressObjectLitSetterReach_ = savedSuppress;
        declare(v->name, initT);
        if (v->init != nullptr && !scope_.isCell(v->name)) {
            noteVarInit(v->name, *v->init, v->isConst);
        }
        return;
    }
    if (const auto* r = ast::exactAs<const ast::ReturnStmt*>(&s)) {
        returnAccum_ = join(returnAccum_, r->value ? expr(*r->value) : Type::undefined());
        return;
    }
    if (const auto* e = ast::exactAs<const ast::ExprStmt*>(&s)) {
        if (scope_.moduleTopLevel && !record_ && !mod_.auditSettled) {
            if (const auto* bin = ast::exactAs<const ast::Binary*>(e->expr.get());
                bin != nullptr && bin->op == ast::BinaryOp::Assign) {
                const ast::Expr* cur = bin->lhs.get();
                while (const auto* ma = ast::exactAs<const ast::MemberAccess*>(cur)) {
                    cur = ma->object.get();
                }
                if (const auto* id = ast::exactAs<const ast::Ident*>(cur);
                    id != nullptr && cur != bin->lhs.get() &&
                    mod_.lazyModuleVars.count(id->name) != 0 &&
                    mod_.reachedModuleVars.count(id->name) == 0) {
                    if (InferMemo* memo = mod_.rec()) {
                        memo->noteBinding(id->name, false, Type::never());
                    }
                    return;
                }
            }
        }
        expr(*e->expr);
        return;
    }
    if (const auto* b = ast::exactAs<const ast::BlockStmt*>(&s)) {
        scopedStmtList(b->stmts, depth + 1);
        return;
    }
    if (const auto* i = ast::exactAs<const ast::IfStmt*>(&s)) {
        ifStmt(*i, depth);
        return;
    }
    if (const auto* w = ast::exactAs<const ast::WhileStmt*>(&s)) {
        LoopParts parts;
        parts.condition = w->condition.get();
        parts.body = &w->body;
        analyzeLoop(parts, depth, s);
        return;
    }
    if (const auto* d = ast::exactAs<const ast::DoWhileStmt*>(&s)) {
        LoopParts parts;
        parts.condition = d->condition.get();
        parts.body = &d->body;
        parts.conditionFirst = false;
        analyzeLoop(parts, depth, s);
        return;
    }
    if (const auto* f = ast::exactAs<const ast::ForStmt*>(&s)) {
        // `for (let i = ...)` binds `i` in the loop's own scope, which
        // spans the condition, the body and the update and ends here.
        std::vector<const ast::Stmt*> initList;
        for (const auto& initStmt : f->init) initList.push_back(initStmt.get());
        const ScopeSave saved = saveDeclarations(mod_.syntax.scopeDeclarations(initList));
        if (!f->init.empty()) {
            pushMarker("init", depth + 1);
            for (const auto& initStmt : f->init) stmt(*initStmt, 0, depth + 2);
        }
        LoopParts parts;
        parts.condition = f->condition.get();
        parts.body = &f->body;
        parts.update = f->update.get();
        analyzeLoop(parts, depth, s);
        restoreDeclarations(saved);
        return;
    }
    if (ast::exactAs<const ast::BreakStmt*>(&s)) {
        if (!breakStack_.empty()) breakStack_.back().push_back(scope_.env);
        return;
    }
    if (ast::exactAs<const ast::ContinueStmt*>(&s)) {
        if (!continueStack_.empty()) continueStack_.back().push_back(scope_.env);
        return;
    }
    if (ast::exactAs<const ast::DebuggerStmt*>(&s)) {
        return;
    }
    if (const auto* sw = ast::exactAs<const ast::SwitchStmt*>(&s)) {
        switchStmt(*sw, depth);
        return;
    }
    if (const auto* tr = ast::exactAs<const ast::TryStmt*>(&s)) {
        tryStmt(*tr, depth);
        return;
    }
    if (const auto* th = ast::exactAs<const ast::ThrowStmt*>(&s)) {
        if (th->value) expr(*th->value);
        return;
    }
    if (const auto* lb = ast::exactAs<const ast::LabeledStmt*>(&s)) {
        // A label changes where a jump inside the statement goes, and
        // nothing about the types the statement produces.
        if (lb->body) stmt(*lb->body, 0, depth + 1);
        return;
    }
    if (const auto* fo = ast::exactAs<const ast::ForOfStmt*>(&s)) {
        keyedLoop(s, fo->iterable.get(), fo->name, fo->pattern.get(), fo->isLet || fo->isConst,
                  fo->body, depth);
        return;
    }
    if (const auto* fi = ast::exactAs<const ast::ForInStmt*>(&s)) {
        keyedLoop(s, fi->object.get(), fi->name, fi->pattern.get(), fi->isLet || fi->isConst,
                  fi->body, depth);
        return;
    }
    if (const auto* cd = ast::exactAs<const ast::ClassDecl*>(&s)) {
        // A class is a constructor function value, and each of its methods is a
        // closure — the same two facts the branch below states about a nested
        // declaration.
        declare(cd->name, Type::function());
        // `|| isAsync` at every method site (inside `analyzeClassBody`): an
        // async function's call value is the PROMISE (27.7.5.1), not what its
        // body returns, which is exactly the generator's reason for forcing
        // dynamic.
        analyzeClassBody(cd->name, cd->methods);
        return;
    }
    if (const auto* fd = ast::exactAs<const ast::FunctionDecl*>(&s)) {
        // A nested declaration is a closure value, so it carries no module
        // function index and no direct call.
        declare(fd->name, Type::function());
        const Type ret = analyzeNested(*fd, fd->name, fd->params, fd->body, fd->span,
                                       fd->isGenerator || fd->isAsync);
        if (!fd->isGenerator && !fd->isAsync) {
            if (ret.is(TypeKind::Never)) {
                scope_.env[fd->name] = Type::functionReturningNever();
                if (scope_.isCell(fd->name)) scope_.cells[fd->name] = Type::functionReturningNever();
            } else if (ret.is(TypeKind::Number)) {
                scope_.env[fd->name] = Type::functionReturningNumber();
                if (scope_.isCell(fd->name)) scope_.cells[fd->name] = Type::functionReturningNumber();
            }
        }
        return;
    }
    // Every statement kind `statementLabel` names has a case above, so this
    // is only reached by one added to the AST and not to this dispatch.
    // Widening is the sound answer to a construct whose effects are unknown,
    // and `stmt` has already refused anything `statementLabel` does not know.
    widenAll();
}

// for-of and for-in: one loop each, whose head binds names this pass
// proves nothing about — the element comes out of an indexed read and the
// key out of an enumeration, and neither has a type here.
//
// Walking the BODY is not an optimization. A call written only inside one of
// these loops was invisible to the widening pass, so a callee could be proven
// `number` while a string reached it from the loop — an unsound proof of
// exactly the shape a non-simple parameter list rules out.
//
// A `let`/`const` head is a fresh binding per iteration, scoped to the loop.
// A `var` head, or a head naming existing bindings, ASSIGNS the enclosing
// bindings — the function's hoisted var among them — which code after the
// loop reads: they are widened, not shadowed.
void FlowAnalyzer::keyedLoop(const ast::Stmt& s, const ast::Expr* source, const std::string& name,
               const ast::BindingPattern* pattern, bool declaresHead,
               const std::vector<ast::StmtPtr>& body, uint32_t depth) {
    if (source) expr(*source);
    std::vector<std::string> headNames =
        pattern ? ast::patternBoundNames(*pattern) : std::vector<std::string>{name};
    if (!declaresHead) {
        widenAssigned(std::unordered_set<std::string>(headNames.begin(), headNames.end()));
        LoopParts parts;
        parts.body = &body;
        analyzeLoop(parts, depth, s);
        return;
    }
    const ScopeSave saved = saveDeclarations(headNames);
    if (pattern) {
        declarePattern(*pattern);
    } else if (!name.empty()) {
        declare(name, Type::dynamic());
    }
    LoopParts parts;
    parts.body = &body;
    analyzeLoop(parts, depth, s);
    restoreDeclarations(saved);
}

// A switch is many paths through one statement list, and this pass models
// no path splitting below a statement. So every case is walked for its
// effects — the case expressions are ordinary code, and so are the bodies
// — and the environment that survives is the entry one, widened. Sound
// because widening only ever loses precision, and it is what makes the
// call sites inside a case visible to the signature fixpoint.
void FlowAnalyzer::switchStmt(const ast::SwitchStmt& sw, uint32_t depth) {
    if (sw.discriminant) expr(*sw.discriminant);
    // A switch IS a breakable statement (ECMA-262 14.12), so an
    // unlabelled `break` inside one targets it and not an enclosing loop.
    breakStack_.emplace_back();
    const Env entry = scope_.env;
    for (const auto& c : sw.cases) {
        if (c.test) expr(*c.test);
        if (c.body.empty()) continue;
        pushMarker(c.test ? "case" : "default", depth + 1);
        scopedStmtList(c.body, depth + 2);
    }
    breakStack_.pop_back();
    scope_.env = entry;
    widenAssigned(mod_.syntax.assignedNames(sw));
    recordMerge(sw, scope_.env);
}

// A try statement is three paths through one construct, and — like a
// switch — this pass models no path splitting below a statement. The
// catch clause is entered from an unknown point in the try block, so
// nothing the try block established survives into it, and nothing either
// of them established survives the statement.
//
// Walking all three matters for more than precision: a call written only inside
// a `try` has to be visible to the call-graph signature fixpoint, and an
// invisible call site is an unsound proof. Only bindings assigned in the try,
// catch, or finally are widened; unmutated bindings preserve their proven types.
void FlowAnalyzer::tryStmt(const ast::TryStmt& t, uint32_t depth) {
    const Env entry = scope_.env;
    pushMarker("block", depth + 1);
    scopedStmtList(t.body, depth + 2);
    const bool leaves = ast::catchAlwaysLeaves(t);
    const Env bodyEnd = leaves ? scope_.env : Env{};
    if (t.hasCatch) {
        const ScopeSave saved =
            saveDeclarations(t.catchPattern
                                 ? ast::patternBoundNames(*t.catchPattern)
                                 : std::vector<std::string>{t.catchName});
        if (t.hasCatchParam) {
            if (t.catchPattern) {
                declarePattern(*t.catchPattern);
            } else {
                // Any value can be thrown, so a catch parameter is the one
                // binding whose type is dynamic by definition rather than
                // for want of a proof.
                declare(t.catchName, Type::dynamic());
            }
        }
        pushMarker("catch", depth + 1);
        scopedStmtList(t.catchBody, depth + 2);
        restoreDeclarations(saved);
    }
    if (t.hasFinally) {
        pushMarker("finally", depth + 1);
        scopedStmtList(t.finallyBody, depth + 2);
    }
    if (leaves) {
        // Only the end of the body goes on past the statement.
        scope_.env = bodyEnd;
    } else {
        scope_.env = entry;
        widenAssigned(mod_.syntax.assignedNames(t));
    }
    recordMerge(t, scope_.env);
}

// One structured loop. The header environment is the join of the loop's
// entry, the end of the body, and every `continue`; iterate until it
// stops moving. Probe iterations never record, so the dump gets the body
// exactly once, from a final run over the converged header.
void FlowAnalyzer::analyzeLoop(const LoopParts& parts, uint32_t depth, const ast::Stmt& stmt) {
    const Span span = stmt.span;
    Env header = scope_.env;
    bool converged = false;
    for (uint32_t iter = 0; iter <= flowIterationBound(header.size() + scope_.cells.size()); ++iter) {
        const Env beforeHeader = header;
        const Env beforeCells = scope_.cells;
        runLoopOnce(parts, header, depth, /*record=*/false);
        header = joinEnv(header, scope_.env);
        for (const Env& e : loopContinues_) header = joinEnv(header, e);
        if (header == beforeHeader && scope_.cells == beforeCells) {
            converged = true;
            break;
        }
    }
    if (!converged) {
        fail(span, "loop binding types did not converge");
        return;
    }

    runLoopOnce(parts, header, depth, record_);
    // The converged header already subsumes the end of the body, so it
    // is also the environment on the loop's normal exit; a `break` can
    // leave from anywhere inside, so those merge in separately.
    Env exit = header;
    for (const Env& e : loopBreaks_) exit = joinEnv(exit, e);
    // One recorded answer for every merge this loop builds. `exit`
    // subsumes the converged header (it is that header joined with the
    // `break` environments), and the header in turn subsumes the entry
    // edge, the end of the body and every `continue` — so this is an
    // upper bound of every edge into the header, the update/condition
    // block and the exit block alike. Lowering needs exactly that: it
    // types the header's parameters before it has lowered the back edge.
    recordMerge(stmt, exit);
    scope_.env = std::move(exit);
}

void FlowAnalyzer::runLoopOnce(const LoopParts& parts, const Env& header, uint32_t depth, bool record) {
    scope_.env = header;
    breakStack_.emplace_back();
    continueStack_.emplace_back();
    const bool saved = record_;
    record_ = record;
    if (parts.conditionFirst && parts.condition != nullptr) expr(*parts.condition);
    if (parts.body != nullptr && !parts.body->empty()) {
        pushMarker("body", depth + 1);
        scopedStmtList(*parts.body, depth + 2);
    }
    if (!parts.conditionFirst && parts.condition != nullptr) expr(*parts.condition);
    if (parts.update != nullptr) expr(*parts.update);
    record_ = saved;
    loopBreaks_ = std::move(breakStack_.back());
    breakStack_.pop_back();
    loopContinues_ = std::move(continueStack_.back());
    continueStack_.pop_back();
}

}  // namespace bronze::types
