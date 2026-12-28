#include "check/prove_js_il_ast_exec.h"

#include "ast/ast.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"

#include <cstdint>
#include <limits>
#include <string>

namespace bronze::check::js_il_detail {

using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {
constexpr uint64_t kCanonicalNanBits = 0x7FF8000000000000ULL;
}  // namespace

void JsAstSymExec::setTopLevelModule(const ast::Module* mod) {
    topLevelFns_.clear();
    ambiguousTopLevelFns_.clear();
    shadowedTopLevel_.clear();
    topLevelMayMutateGlobals_ = false;
    if (!mod) return;
    for (const auto& sp : mod->body) {
        if (!sp) continue;
        if (const auto* fd = ast::exactAs<const ast::FunctionDecl*>(sp.get())) {
            if (fd->name.empty()) continue;
            if (topLevelFns_.count(fd->name)) {
                ambiguousTopLevelFns_.insert(fd->name);
            } else {
                topLevelFns_[fd->name] = fd;
            }
        } else if (const auto* ex = ast::exactAs<const ast::ExportNamesDecl*>(sp.get())) {
            if (ex->hasFrom) topLevelMayMutateGlobals_ = true;
            continue;
        } else if (const auto* vd = ast::exactAs<const ast::VarDecl*>(sp.get())) {
            if (!vd->name.empty()) shadowedTopLevel_.insert(vd->name);
            if (vd->pattern) {
                for (const auto& bound : ast::patternBoundNames(*vd->pattern)) {
                    shadowedTopLevel_.insert(bound);
                }
            }
            topLevelMayMutateGlobals_ = true;
        } else if (const auto* cd = ast::exactAs<const ast::ClassDecl*>(sp.get())) {
            if (!cd->name.empty()) shadowedTopLevel_.insert(cd->name);
            topLevelMayMutateGlobals_ = true;
        } else if (const auto* id = ast::exactAs<const ast::ImportDecl*>(sp.get())) {
            for (const auto& spec : id->specifiers) {
                if (!spec.local.empty()) shadowedTopLevel_.insert(spec.local);
            }
            topLevelMayMutateGlobals_ = true;
        } else {
            topLevelMayMutateGlobals_ = true;
        }
    }
}

bool JsAstSymExec::checkNoHoistedDecls(const std::vector<ast::StmtPtr>& stmts,
                                       std::string& err) const {
    for (const auto& sp : stmts) {
        if (!sp) continue;
        if (const auto* blk = ast::exactAs<const ast::BlockStmt*>(sp.get())) {
            if (!checkNoHoistedDecls(blk->stmts, err)) return false;
        } else if (const auto* vd = ast::exactAs<const ast::VarDecl*>(sp.get())) {
            if (vd->isVar || vd->isUsing || vd->isAwaitUsing || vd->pattern || vd->name.empty()) {
                err = "var/using/destructuring declarations unsupported in JS->IL TV";
                return false;
            }
        } else if (const auto* ifs = ast::exactAs<const ast::IfStmt*>(sp.get())) {
            if (!checkNoHoistedDecls(ifs->thenBody, err) ||
                !checkNoHoistedDecls(ifs->elseBody, err)) {
                return false;
            }
        } else if (const auto* sw = ast::exactAs<const ast::SwitchStmt*>(sp.get())) {
            for (const auto& c : sw->cases) {
                if (!checkNoHoistedDecls(c.body, err)) return false;
            }
        } else if (const auto* wh = ast::exactAs<const ast::WhileStmt*>(sp.get())) {
            if (!checkNoHoistedDecls(wh->body, err)) return false;
        } else if (const auto* dw = ast::exactAs<const ast::DoWhileStmt*>(sp.get())) {
            if (!checkNoHoistedDecls(dw->body, err)) return false;
        } else if (const auto* fr = ast::exactAs<const ast::ForStmt*>(sp.get())) {
            if (!checkNoHoistedDecls(fr->init, err) || !checkNoHoistedDecls(fr->body, err)) {
                return false;
            }
        } else if (ast::exactAs<const ast::ExprStmt*>(sp.get()) ||
                   ast::exactAs<const ast::ReturnStmt*>(sp.get()) ||
                   ast::exactAs<const ast::BreakStmt*>(sp.get()) ||
                   ast::exactAs<const ast::ContinueStmt*>(sp.get())) {
            continue;
        } else {
            err = "unsupported or hoisted nested declaration/statement in JS->IL TV";
            return false;
        }
    }
    return true;
}

void JsAstSymExec::setInnerBindings(const InnerBindings& inner) {
    shadowedTopLevel_.insert(inner.names.begin(), inner.names.end());
    if (inner.mentionsEval) topLevelMayMutateGlobals_ = true;
}

bool JsAstSymExec::evalMathIntrinsic(const std::string& method,
                                     const std::vector<JsSymVal>& args,
                                     JsSymVal& out,
                                     std::string& err) {
    for (const auto& av : args) {
        if (!rejectIfTa(av, "Math intrinsic argument", err)) return false;
    }
    BVNodeId nan64 = ctx_.make_const(kCanonicalNanBits, 64);
    if (method == "abs") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        out = makeNum(ctx_.make_unary(BVOp::FAbs, toNumber(args[0]), 64));
        return true;
    }
    if (method == "min" || method == "max") {
        if (args.empty()) {
            const double inf = std::numeric_limits<double>::infinity();
            out = makeF64Lit(method == "min" ? inf : -inf);
            return true;
        }
        BVNodeId acc = toNumber(args[0]);
        for (size_t k = 1; k < args.size(); ++k) {
            BVNodeId rhs = toNumber(args[k]);
            BVNodeId anyNan = bOr(ctx_.make_binary(BVOp::FNe, acc, acc, 1),
                                  ctx_.make_binary(BVOp::FNe, rhs, rhs, 1));
            BVNodeId ord = ctx_.make_binary((method == "min") ? BVOp::FMin : BVOp::FMax, acc, rhs, 64);
            acc = ctx_.make_ite(anyNan, nan64, ord);
        }
        out = makeNum(acc);
        return true;
    }
    if (method == "imul") {
        if (args.size() < 2) { out = makeNum(zero64_); return true; }
        BVNodeId a32 = toInt32(args[0]);
        BVNodeId b32 = toInt32(args[1]);
        BVNodeId prod32 = ctx_.make_binary(BVOp::Mul, a32, b32, 32);
        out = makeNum(ctx_.make_unary(BVOp::SiToFp, prod32, 64));
        return true;
    }
    if (method == "clz32") {
        if (args.empty()) { out = makeF64Lit(32.0); return true; }
        BVNodeId in64 = ctx_.make_sext(toInt32(args[0]), 32);
        BVNodeId clz = makeClz32Symbolic(ctx_, in64);
        out = makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_extract(clz, 31, 0), 64));
        return true;
    }
    if (method == "sign") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        BVNodeId a = toNumber(args[0]);
        BVNodeId res = ctx_.make_ite(
            ctx_.make_binary(BVOp::FNe, a, a, 1), a,
            ctx_.make_ite(ctx_.make_binary(BVOp::FEq, a, zero64_, 1), a,
                          ctx_.make_ite(ctx_.make_binary(BVOp::FLt, a, zero64_, 1),
                                        makeF64ConstNode(ctx_, -1.0), makeF64ConstNode(ctx_, 1.0))));
        out = makeNum(res);
        return true;
    }
    if (method == "fround") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        BVNodeId a = toNumber(args[0]);
        out = makeNum(ctx_.make_unary(BVOp::FpExt, ctx_.make_unary(BVOp::FpTrunc, a, 32), 64));
        return true;
    }
    if (method == "trunc") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        out = makeNum(evalFloatTruncSymbolic(ctx_, toNumber(args[0])));
        return true;
    }
    if (method == "floor") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        out = makeNum(ctx_.make_unary(BVOp::FFloor, toNumber(args[0]), 64));
        return true;
    }
    if (method == "ceil") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        out = makeNum(ctx_.make_unary(BVOp::FCeil, toNumber(args[0]), 64));
        return true;
    }
    if (method == "round") {
        if (args.empty()) { out = makeNum(nan64); return true; }
        out = makeNum(evalFloatRoundSymbolic(ctx_, toNumber(args[0])));
        return true;
    }
    err = "unsupported Math." + method + " intrinsic in JS->IL TV";
    return false;
}

bool JsAstSymExec::evalHelperCall(const ast::FunctionDecl& callee,
                                  const std::vector<JsSymVal>& args,
                                  BVNodeId guard,
                                  JsSymVal& out,
                                  std::string& err) {
    if (callee.isAsync || callee.isGenerator) {
        err = "async/generator helper function unsupported in JS->IL TV";
        return false;
    }
    if (callDepth_ >= kMaxCallDepth) {
        err = "helper call depth exceeds bound in JS->IL TV";
        return false;
    }
    if (activeCalls_.count(&callee)) {
        err = "recursive helper call '" + callee.name + "' unsupported in JS->IL TV";
        return false;
    }
    std::vector<ScopeFrame> savedScopes = std::move(scopes_);
    JsSymVal savedRet = retVal_;
    BVNodeId savedHasRet = hasReturned_;
    BVNodeId savedExceed = exceeded_;

    scopes_.clear();
    scopes_.push_back({});
    retVal_ = makeUndef();
    hasReturned_ = zero1_;
    exceeded_ = zero1_;
    activeCalls_.insert(&callee);
    ++callDepth_;

    bool ok = true;
    for (size_t i = 0; i < callee.params.size(); ++i) {
        const auto& p = callee.params[i];
        if (p.isRest || p.pattern || p.defaultValue || p.name.empty()) {
            err = "destructuring, rest, or default parameters in helper unsupported in JS->IL TV";
            ok = false;
            break;
        }
        if (scopes_.back().bindings.count(p.name)) {
            err = "duplicate parameter name in helper unsupported in JS->IL TV";
            ok = false;
            break;
        }
        const JsSymVal pv = (i < args.size()) ? args[i] : makeUndef();
        scopes_.back().bindings[p.name] = BindingSlot{pv, false, one1_};
    }
    if (ok) {
        ok = checkNoHoistedDecls(callee.body, err);
    }
    if (ok) {
        ok = preinstantiateStmts(callee.body, err);
    }
    if (ok) {
        BVNodeId subAlive = guard;
        ok = execStmtList(callee.body, subAlive, nullptr, nullptr, err);
    }

    const JsSymVal subRet = retVal_;
    const BVNodeId subExceed = exceeded_;

    --callDepth_;
    activeCalls_.erase(&callee);
    scopes_ = std::move(savedScopes);
    retVal_ = savedRet;
    hasReturned_ = savedHasRet;
    exceeded_ = bOr(savedExceed, bAnd(guard, subExceed));

    if (!ok) return false;
    out = subRet;
    return true;
}

}  // namespace bronze::check::js_il_detail
