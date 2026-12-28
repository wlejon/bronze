#include "check/prove_js_il_ast_exec.h"

#include "ast/ast.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace bronze::check::js_il_detail {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {
constexpr uint64_t kCanonicalNanBits = 0x7FF8000000000000ULL;
}  // namespace

JsAstSymExec::JsAstSymExec(BVContext& ctx, bool floatMode, uint32_t loopBound)
    : ctx_(ctx), floatMode_(floatMode), loopBound_(std::max(1u, loopBound)) {
    zero1_ = ctx_.make_const(0, 1);
    one1_ = ctx_.make_const(1, 1);
    zero64_ = ctx_.make_const(0, 64);
    kNum_ = ctx_.make_const(kKindNumber, kKindWidth);
    kBool_ = ctx_.make_const(kKindBool, kKindWidth);
    kUndef_ = ctx_.make_const(kKindNullish, kKindWidth);
    kNull_ = ctx_.make_const(kKindNull, kKindWidth);
    retVal_ = makeUndef();
    hasReturned_ = zero1_;
    exceeded_ = zero1_;
}

bool JsAstSymExec::executeFunction(const JsFunction& fn,
                                   const std::vector<BVNodeId>& argNodes,
                                   std::string& err) {
    if (!floatMode_) {
        err = "JS->IL certified TV requires floatMode=true for exact IEEE-754 semantics";
        return false;
    }
    if (fn.isAsync || fn.isGenerator) {
        err = "async/generator functions unsupported in JS->IL TV";
        return false;
    }
    scopes_.clear();
    scopes_.push_back({});
    activeCalls_.clear();
    activeCalls_.insert(fn.node);
    callDepth_ = 0;
    if (fn.params->size() != argNodes.size()) {
        err = "AST parameter count differs from IL parameter count";
        return false;
    }
    for (size_t i = 0; i < fn.params->size(); ++i) {
        const auto& p = (*fn.params)[i];
        if (p.isRest || p.pattern || p.defaultValue || p.name.empty()) {
            err = "destructuring, rest, or default parameters unsupported in JS->IL TV";
            return false;
        }
        if (scopes_.back().bindings.count(p.name)) {
            err = "duplicate parameter name unsupported in JS->IL TV";
            return false;
        }
        size_t taSlot = 0;
        if (taState_ && taState_->findByParam(static_cast<uint32_t>(i), &taSlot)) {
            scopes_.back().bindings[p.name] = BindingSlot{JsSymVal{zero64_, kNum_, static_cast<int>(taSlot)}, false, one1_};
        } else {
            scopes_.back().bindings[p.name] = BindingSlot{JsSymVal{argNodes[i], kNum_, -1}, false, one1_};
        }
    }

    // Reject any hoisted nested `function` or `var` declarations anywhere in the body
    // (including after an unconditional `return`), before pre-instantiating lexical TDZ slots.
    if (!checkNoHoistedDecls(*fn.body, err)) return false;

    // ECMA-262 §15.2.1: top-level lexical declarations share the function body scope
    // (cannot redeclare parameter names) and enter TDZ before any statement executes.
    if (!preinstantiateStmts(*fn.body, err)) return false;

    BVNodeId alive = one1_;
    if (!execStmtList(*fn.body, alive, nullptr, nullptr, err)) return false;
    if (taError_) {
        err = taErrorMsg_;
        return false;
    }
    return true;
}

JsSymVal JsAstSymExec::makeNum(BVNodeId v) const { return JsSymVal{v, kNum_}; }
JsSymVal JsAstSymExec::makeBool(BVNodeId b1) const { return JsSymVal{ctx_.make_zext(b1, 63), kBool_}; }
JsSymVal JsAstSymExec::makeUndef() const { return JsSymVal{zero64_, kUndef_}; }
JsSymVal JsAstSymExec::makeNull() const { return JsSymVal{zero64_, kNull_}; }

JsSymVal JsAstSymExec::makeF64Lit(double d) const {
    if (floatMode_) return makeNum(makeF64ConstNode(ctx_, d));
    return makeNum(ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(d)), 64));
}

JsSymVal JsAstSymExec::selectVal(BVNodeId cond, const JsSymVal& t, const JsSymVal& f) const {
    if (cond == one1_) return t;
    if (cond == zero1_) return f;
    if (t.taSlot >= 0 || f.taSlot >= 0) {
        if (t.taSlot == f.taSlot) return t;
        const_cast<JsAstSymExec*>(this)->taError_ = true;
        const_cast<JsAstSymExec*>(this)->taErrorMsg_ = "TypedArray handle merged with distinct value across branch";
        return t;
    }
    return JsSymVal{ctx_.make_ite(cond, t.val, f.val), ctx_.make_ite(cond, t.kind, f.kind), -1};
}

BVNodeId JsAstSymExec::bAnd(BVNodeId a, BVNodeId b) const {
    if (a == zero1_ || b == zero1_) return zero1_;
    if (a == one1_) return b;
    if (b == one1_) return a;
    return ctx_.make_binary(BVOp::And, a, b, 1);
}

BVNodeId JsAstSymExec::bOr(BVNodeId a, BVNodeId b) const {
    if (a == one1_ || b == one1_) return one1_;
    if (a == zero1_) return b;
    if (b == zero1_) return a;
    return ctx_.make_binary(BVOp::Or, a, b, 1);
}

BVNodeId JsAstSymExec::bNot(BVNodeId a) const {
    if (a == zero1_) return one1_;
    if (a == one1_) return zero1_;
    return ctx_.make_unary(BVOp::Not, a, 1);
}

BVNodeId JsAstSymExec::toBoolean(const JsSymVal& v) const {
    BVNodeId isNum = ctx_.make_binary(BVOp::Eq, v.kind, kNum_, 1);
    BVNodeId isBool = ctx_.make_binary(BVOp::Eq, v.kind, kBool_, 1);
    BVNodeId numTruth = floatMode_
        ? bAnd(ctx_.make_binary(BVOp::FEq, v.val, v.val, 1),
               ctx_.make_binary(BVOp::FNe, v.val, zero64_, 1))
        : ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1);
    BVNodeId boolTruth = ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1);
    return bOr(bAnd(isNum, numTruth), bAnd(isBool, boolTruth));
}

BVNodeId JsAstSymExec::toNumber(const JsSymVal& v) const {
    BVNodeId isNum = ctx_.make_binary(BVOp::Eq, v.kind, kNum_, 1);
    BVNodeId isBool = ctx_.make_binary(BVOp::Eq, v.kind, kBool_, 1);
    BVNodeId isNull = ctx_.make_binary(BVOp::Eq, v.kind, kNull_, 1);
    BVNodeId oneNum = floatMode_ ? makeF64ConstNode(ctx_, 1.0) : ctx_.make_const(1, 64);
    BVNodeId nanNum = floatMode_ ? ctx_.make_const(kCanonicalNanBits, 64) : zero64_;
    BVNodeId boolNum = ctx_.make_ite(ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1), oneNum, zero64_);
    BVNodeId r = ctx_.make_ite(isNull, zero64_, nanNum);
    r = ctx_.make_ite(isBool, boolNum, r);
    return ctx_.make_ite(isNum, v.val, r);
}

BVNodeId JsAstSymExec::toInt32(const JsSymVal& v) const {
    BVNodeId num = toNumber(v);
    if (!floatMode_) return ctx_.make_extract(num, 31, 0);
    return evalFloatToInt32Node(ctx_, num);
}

JsSymVal JsAstSymExec::fromInt32(BVNodeId v32) const {
    BVNodeId s64 = ctx_.make_sext(v32, 32);
    return makeNum(floatMode_ ? ctx_.make_unary(BVOp::SiToFp, s64, 64) : s64);
}

JsSymVal JsAstSymExec::fromUint32(BVNodeId v32) const {
    BVNodeId z64 = ctx_.make_zext(v32, 32);
    return makeNum(floatMode_ ? ctx_.make_unary(BVOp::SiToFp, z64, 64) : z64);
}

BVNodeId JsAstSymExec::strictEq(const JsSymVal& a, const JsSymVal& b) const {
    BVNodeId sameKind = ctx_.make_binary(BVOp::Eq, a.kind, b.kind, 1);
    BVNodeId isNum = ctx_.make_binary(BVOp::Eq, a.kind, kNum_, 1);
    BVNodeId isBool = ctx_.make_binary(BVOp::Eq, a.kind, kBool_, 1);
    BVNodeId numEq = floatMode_
        ? ctx_.make_binary(BVOp::FEq, a.val, b.val, 1)
        : ctx_.make_binary(BVOp::Eq, a.val, b.val, 1);
    BVNodeId boolEq = ctx_.make_binary(BVOp::Eq,
        ctx_.make_binary(BVOp::Ne, a.val, zero64_, 1),
        ctx_.make_binary(BVOp::Ne, b.val, zero64_, 1), 1);
    BVNodeId valEq = ctx_.make_ite(isNum, numEq, ctx_.make_ite(isBool, boolEq, one1_));
    return bAnd(sameKind, valEq);
}

BVNodeId JsAstSymExec::abstractEq(const JsSymVal& a, const JsSymVal& b) const {
    BVNodeId aNullish = bOr(ctx_.make_binary(BVOp::Eq, a.kind, kNull_, 1),
                            ctx_.make_binary(BVOp::Eq, a.kind, kUndef_, 1));
    BVNodeId bNullish = bOr(ctx_.make_binary(BVOp::Eq, b.kind, kNull_, 1),
                            ctx_.make_binary(BVOp::Eq, b.kind, kUndef_, 1));
    BVNodeId bothNullish = bAnd(aNullish, bNullish);
    BVNodeId neitherNullish = bAnd(bNot(aNullish), bNot(bNullish));
    BVNodeId na = toNumber(a), nb = toNumber(b);
    BVNodeId numEq = floatMode_
        ? ctx_.make_binary(BVOp::FEq, na, nb, 1)
        : ctx_.make_binary(BVOp::Eq, na, nb, 1);
    return bOr(bothNullish, bAnd(neitherNullish, numEq));
}

BindingSlot* JsAstSymExec::lookupBinding(const std::string& name) {
    for (size_t i = scopes_.size(); i > 0; --i) {
        auto it = scopes_[i - 1].bindings.find(name);
        if (it != scopes_[i - 1].bindings.end()) return &it->second;
    }
    return nullptr;
}

bool JsAstSymExec::checkInitialized(const std::string& name, const BindingSlot& slot,
                                    BVNodeId guard, std::string& err) const {
    auto implies1 = [&](auto& self, BVNodeId premise, BVNodeId concl, int depth) -> bool {
        if (premise == zero1_ || concl == one1_ || premise == concl) return true;
        if (depth <= 0) return false;
        const auto& pn = ctx_.nodes()[premise];
        if (pn.op == BVOp::And && pn.width == 1) {
            if (self(self, pn.a, concl, depth - 1) || self(self, pn.b, concl, depth - 1)) return true;
        }
        if (pn.op == BVOp::Or && pn.width == 1) {
            if (self(self, pn.a, concl, depth - 1) && self(self, pn.b, concl, depth - 1)) return true;
        }
        const auto& cn = ctx_.nodes()[concl];
        if (cn.op == BVOp::Or && cn.width == 1) {
            if (self(self, premise, cn.a, depth - 1) || self(self, premise, cn.b, depth - 1)) return true;
        }
        return false;
    };
    if (!implies1(implies1, guard, slot.initialized, 16) &&
        bAnd(guard, bNot(slot.initialized)) != zero1_) {
        err = "potential TDZ ReferenceError access to lexical binding '" + name + "'";
        return false;
    }
    return true;
}

bool JsAstSymExec::preinstantiateStmts(const std::vector<ast::StmtPtr>& stmts, std::string& err) {
    for (const auto& sp : stmts) {
        if (!sp) continue;
        if (const auto* vd = ast::exactAs<const ast::VarDecl*>(sp.get())) {
            if (vd->isVar || vd->isUsing || vd->isAwaitUsing || vd->pattern || vd->name.empty()) {
                err = "var/using/destructuring declarations unsupported in JS->IL TV";
                return false;
            }
            if (scopes_.back().bindings.count(vd->name)) {
                err = "duplicate lexical binding '" + vd->name + "' in same scope";
                return false;
            }
            scopes_.back().bindings[vd->name] = BindingSlot{makeUndef(), vd->isConst, zero1_};
        }
    }
    return true;
}

bool JsAstSymExec::preinstantiateSwitch(const std::vector<ast::SwitchCase>& cases, std::string& err) {
    for (const auto& c : cases) {
        if (!preinstantiateStmts(c.body, err)) return false;
    }
    return true;
}

std::vector<ScopeFrame> JsAstSymExec::snapshotScopes() const { return scopes_; }

void JsAstSymExec::mergeScopes(BVNodeId cond, const std::vector<ScopeFrame>& thenScopes,
                               const std::vector<ScopeFrame>& elseScopes) {
    const size_t n = std::min({scopes_.size(), thenScopes.size(), elseScopes.size()});
    for (size_t i = 0; i < n; ++i) {
        for (auto& [k, slot] : scopes_[i].bindings) {
            auto itT = thenScopes[i].bindings.find(k);
            auto itE = elseScopes[i].bindings.find(k);
            if (itT != thenScopes[i].bindings.end() && itE != elseScopes[i].bindings.end()) {
                slot.value = selectVal(cond, itT->second.value, itE->second.value);
                slot.initialized = bOr(bAnd(cond, itT->second.initialized),
                                       bAnd(bNot(cond), itE->second.initialized));
            }
        }
    }
}

bool JsAstSymExec::evalBinaryOp(ast::BinaryOp op, const JsSymVal& lv, const JsSymVal& rv,
                                JsSymVal& out, std::string& err) {
    if (!rejectIfTa(lv, "binary expression", err) || !rejectIfTa(rv, "binary expression", err)) return false;
    switch (op) {
        case ast::BinaryOp::Add: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeNum(floatMode_ ? ctx_.make_binary(BVOp::FAdd, a, b, 64)
                                     : ctx_.make_binary(BVOp::Add, a, b, 64));
            return true;
        }
        case ast::BinaryOp::Sub: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeNum(floatMode_ ? ctx_.make_binary(BVOp::FSub, a, b, 64)
                                     : ctx_.make_binary(BVOp::Sub, a, b, 64));
            return true;
        }
        case ast::BinaryOp::Mul: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeNum(floatMode_ ? ctx_.make_binary(BVOp::FMul, a, b, 64)
                                     : ctx_.make_binary(BVOp::Mul, a, b, 64));
            return true;
        }
        case ast::BinaryOp::Div: {
            if (!floatMode_) { err = "integer-mode division unsupported"; return false; }
            out = makeNum(ctx_.make_binary(BVOp::FDiv, toNumber(lv), toNumber(rv), 64));
            return true;
        }
        case ast::BinaryOp::BitAnd:
            out = fromInt32(ctx_.make_binary(BVOp::And, toInt32(lv), toInt32(rv), 32));
            return true;
        case ast::BinaryOp::BitOr:
            out = fromInt32(ctx_.make_binary(BVOp::Or, toInt32(lv), toInt32(rv), 32));
            return true;
        case ast::BinaryOp::BitXor:
            out = fromInt32(ctx_.make_binary(BVOp::Xor, toInt32(lv), toInt32(rv), 32));
            return true;
        case ast::BinaryOp::Shl: {
            BVNodeId sh = ctx_.make_binary(BVOp::And, toInt32(rv), ctx_.make_const(31, 32), 32);
            out = fromInt32(ctx_.make_binary(BVOp::Shl, toInt32(lv), sh, 32));
            return true;
        }
        case ast::BinaryOp::Shr: {
            BVNodeId sh = ctx_.make_binary(BVOp::And, toInt32(rv), ctx_.make_const(31, 32), 32);
            out = fromInt32(ctx_.make_binary(BVOp::AShr, toInt32(lv), sh, 32));
            return true;
        }
        case ast::BinaryOp::UShr: {
            BVNodeId sh = ctx_.make_binary(BVOp::And, toInt32(rv), ctx_.make_const(31, 32), 32);
            out = fromUint32(ctx_.make_binary(BVOp::LShr, toInt32(lv), sh, 32));
            return true;
        }
        case ast::BinaryOp::Less: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeBool(floatMode_ ? ctx_.make_binary(BVOp::FLt, a, b, 1)
                                      : ctx_.make_binary(BVOp::Slt, a, b, 1));
            return true;
        }
        case ast::BinaryOp::LessEqual: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeBool(floatMode_ ? ctx_.make_binary(BVOp::FLe, a, b, 1)
                                      : ctx_.make_binary(BVOp::Sle, a, b, 1));
            return true;
        }
        case ast::BinaryOp::Greater: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeBool(floatMode_ ? ctx_.make_binary(BVOp::FGt, a, b, 1)
                                      : ctx_.make_binary(BVOp::Sgt, a, b, 1));
            return true;
        }
        case ast::BinaryOp::GreaterEqual: {
            BVNodeId a = toNumber(lv), b = toNumber(rv);
            out = makeBool(floatMode_ ? ctx_.make_binary(BVOp::FGe, a, b, 1)
                                      : ctx_.make_binary(BVOp::Sge, a, b, 1));
            return true;
        }
        case ast::BinaryOp::StrictEq: out = makeBool(strictEq(lv, rv)); return true;
        case ast::BinaryOp::StrictNe: out = makeBool(bNot(strictEq(lv, rv))); return true;
        case ast::BinaryOp::Eq: out = makeBool(abstractEq(lv, rv)); return true;
        case ast::BinaryOp::Ne: out = makeBool(bNot(abstractEq(lv, rv))); return true;
        default:
            err = std::string("unsupported binary op '") + ast::binaryOpName(op) + "' in JS->IL TV";
            return false;
    }
}

bool JsAstSymExec::evalExpr(const ast::Expr& expr, BVNodeId guard, JsSymVal& out, std::string& err) {
    if (const auto* n = ast::exactAs<const ast::NumberLit*>(&expr)) {
        if (!floatMode_ && (!std::isfinite(n->value) || std::trunc(n->value) != n->value)) {
            err = "non-integer literal unsupported in integer mode";
            return false;
        }
        out = makeF64Lit(n->value);
        return true;
    }
    if (const auto* b = ast::exactAs<const ast::BoolLit*>(&expr)) {
        out = makeBool(b->value ? one1_ : zero1_);
        return true;
    }
    if (ast::exactAs<const ast::NullLit*>(&expr)) { out = makeNull(); return true; }
    if (ast::exactAs<const ast::UndefinedLit*>(&expr)) { out = makeUndef(); return true; }
    if (const auto* id = ast::exactAs<const ast::Ident*>(&expr)) {
        if (BindingSlot* slot = lookupBinding(id->name)) {
            if (!checkInitialized(id->name, *slot, guard, err)) return false;
            out = slot->value;
            return true;
        }
        if (id->name == "undefined" || id->name == "NaN" || id->name == "Infinity") {
            if (shadowedTopLevel_.count(id->name) || topLevelFns_.count(id->name) ||
                topLevelMayMutateGlobals_) {
                err = "shadowed or potentially mutated global identifier '" + id->name + "' unsupported in pure JS->IL TV";
                return false;
            }
            if (id->name == "undefined") { out = makeUndef(); return true; }
            if (id->name == "NaN" && floatMode_) { out = makeNum(ctx_.make_const(kCanonicalNanBits, 64)); return true; }
            if (id->name == "Infinity" && floatMode_) { out = makeF64Lit(INFINITY); return true; }
        }
        err = "unresolved or free identifier '" + id->name + "' unsupported in pure JS->IL TV";
        return false;
    }
    if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(&expr)) {
        if (!taState_ || mem->optional || mem->isPrivate || !mem->object || mem->property != "length") {
            err = "unsupported member access in pure JS->IL TV";
            return false;
        }
        JsSymVal ov;
        if (!evalExpr(*mem->object, guard, ov, err)) return false;
        if (ov.taSlot < 0 || static_cast<size_t>(ov.taSlot) >= taState_->buffers.size()) {
            err = "only certified TypedArray .length access is supported in JS->IL TV";
            return false;
        }
        out = makeF64Lit(static_cast<double>(taState_->buffers[ov.taSlot].length));
        return true;
    }
    if (const auto* idx = ast::exactAs<const ast::IndexAccess*>(&expr)) {
        if (!taState_ || idx->optional || idx->isFieldDefine || !idx->object || !idx->index) {
            err = "unsupported index access in pure JS->IL TV";
            return false;
        }
        JsSymVal ov, iv;
        if (!evalExpr(*idx->object, guard, ov, err)) return false;
        if (ov.taSlot < 0 || static_cast<size_t>(ov.taSlot) >= taState_->buffers.size()) {
            err = "index access receiver must be a certified TypedArray in JS->IL TV";
            return false;
        }
        if (!evalExpr(*idx->index, guard, iv, err)) return false;
        if (!rejectIfTa(iv, "index operand", err)) return false;
        out = makeNum(taState_->readElementF64(ctx_, static_cast<size_t>(ov.taSlot), iv.val, iv.kind, guard));
        return true;
    }
    if (const auto* u = ast::exactAs<const ast::Unary*>(&expr)) {
        if (u->op == ast::UnaryOp::PreInc || u->op == ast::UnaryOp::PreDec ||
            u->op == ast::UnaryOp::PostInc || u->op == ast::UnaryOp::PostDec) {
            const ast::BinaryOp bop = (u->op == ast::UnaryOp::PreInc || u->op == ast::UnaryOp::PostInc)
                                          ? ast::BinaryOp::Add : ast::BinaryOp::Sub;
            if (const auto* idx = ast::exactAs<const ast::IndexAccess*>(u->operand.get())) {
                if (!taState_ || idx->optional || idx->isFieldDefine || !idx->object || !idx->index) {
                    err = "unsupported indexed ++/-- in JS->IL TV";
                    return false;
                }
                JsSymVal ov, iv;
                if (!evalExpr(*idx->object, guard, ov, err)) return false;
                if (ov.taSlot < 0 || static_cast<size_t>(ov.taSlot) >= taState_->buffers.size()) {
                    err = "indexed ++/-- receiver must be a certified TypedArray in JS->IL TV";
                    return false;
                }
                if (!evalExpr(*idx->index, guard, iv, err)) return false;
                if (!rejectIfTa(iv, "index operand", err)) return false;
                const JsSymVal oldNum = makeNum(taState_->readElementF64(
                    ctx_, static_cast<size_t>(ov.taSlot), iv.val, iv.kind, guard));
                JsSymVal nextVal;
                if (!evalBinaryOp(bop, oldNum, makeF64Lit(1.0), nextVal, err)) return false;
                taState_->writeElementF64(ctx_, static_cast<size_t>(ov.taSlot), iv.val, iv.kind,
                                          nextVal.val, nextVal.kind, guard);
                out = (u->op == ast::UnaryOp::PreInc || u->op == ast::UnaryOp::PreDec) ? nextVal : oldNum;
                return true;
            }
            const auto* target = ast::exactAs<const ast::Ident*>(u->operand.get());
            if (!target) { err = "non-identifier ++/-- unsupported in JS->IL TV"; return false; }
            BindingSlot* slot = lookupBinding(target->name);
            if (!slot || slot->isConst) { err = "unknown or const target for ++/-- in JS->IL TV"; return false; }
            if (!checkInitialized(target->name, *slot, guard, err)) return false;
            if (!rejectIfTa(slot->value, "++/--", err)) return false;
            const JsSymVal oldNum = makeNum(toNumber(slot->value));
            JsSymVal nextVal;
            if (!evalBinaryOp(bop, oldNum, makeF64Lit(1.0), nextVal, err)) return false;
            slot->value = selectVal(guard, nextVal, slot->value);
            out = (u->op == ast::UnaryOp::PreInc || u->op == ast::UnaryOp::PreDec) ? nextVal : oldNum;
            return true;
        }
        JsSymVal ov;
        if (!evalExpr(*u->operand, guard, ov, err)) return false;
        if (!rejectIfTa(ov, "unary expression", err)) return false;
        switch (u->op) {
            case ast::UnaryOp::Not: out = makeBool(bNot(toBoolean(ov))); return true;
            case ast::UnaryOp::BitNot: out = fromInt32(ctx_.make_unary(BVOp::Not, toInt32(ov), 32)); return true;
            case ast::UnaryOp::Posate: out = makeNum(toNumber(ov)); return true;
            case ast::UnaryOp::Negate: {
                BVNodeId num = toNumber(ov);
                out = makeNum(floatMode_ ? ctx_.make_unary(BVOp::FNeg, num, 64)
                                         : ctx_.make_unary(BVOp::Neg, num, 64));
                return true;
            }
            case ast::UnaryOp::Void: out = makeUndef(); return true;
            default:
                err = std::string("unsupported unary op '") + ast::unaryOpName(u->op) + "' in JS->IL TV";
                return false;
        }
    }
    if (const auto* t = ast::exactAs<const ast::Ternary*>(&expr)) {
        JsSymVal cv;
        if (!evalExpr(*t->condition, guard, cv, err)) return false;
        if (!rejectIfTa(cv, "ternary condition", err)) return false;
        BVNodeId c1 = toBoolean(cv);
        auto pre = snapshotScopes();
        auto preTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
        JsSymVal tv, ev;
        if (!evalExpr(*t->thenExpr, bAnd(guard, c1), tv, err)) return false;
        auto thenScopes = snapshotScopes();
        auto thenTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
        scopes_ = pre;
        if (taState_) taState_->restoreElems(preTa);
        if (!evalExpr(*t->elseExpr, bAnd(guard, bNot(c1)), ev, err)) return false;
        auto elseScopes = snapshotScopes();
        auto elseTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
        mergeScopes(c1, thenScopes, elseScopes);
        if (taState_) taState_->mergeElems(ctx_, c1, thenTa, elseTa);
        out = selectVal(c1, tv, ev);
        return !taError_ ? true : (err = taErrorMsg_, false);
    }
    if (const auto* b = ast::exactAs<const ast::Binary*>(&expr)) {
        if (b->op == ast::BinaryOp::Comma) {
            JsSymVal dummy;
            if (!evalExpr(*b->lhs, guard, dummy, err)) return false;
            return evalExpr(*b->rhs, guard, out, err);
        }
        if (b->op == ast::BinaryOp::LogicalAnd || b->op == ast::BinaryOp::LogicalOr ||
            b->op == ast::BinaryOp::NullishCoalescing) {
            JsSymVal lv;
            if (!evalExpr(*b->lhs, guard, lv, err)) return false;
            if (!rejectIfTa(lv, "logical operator", err)) return false;
            BVNodeId evalRhs = (b->op == ast::BinaryOp::LogicalAnd) ? toBoolean(lv)
                             : (b->op == ast::BinaryOp::LogicalOr)  ? bNot(toBoolean(lv))
                             : bOr(ctx_.make_binary(BVOp::Eq, lv.kind, kNull_, 1),
                                   ctx_.make_binary(BVOp::Eq, lv.kind, kUndef_, 1));
            auto pre = snapshotScopes();
            auto preTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
            JsSymVal rv;
            if (!evalExpr(*b->rhs, bAnd(guard, evalRhs), rv, err)) return false;
            if (!rejectIfTa(rv, "logical operator", err)) return false;
            auto rhsScopes = snapshotScopes();
            auto rhsTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
            mergeScopes(evalRhs, rhsScopes, pre);
            if (taState_) taState_->mergeElems(ctx_, evalRhs, rhsTa, preTa);
            out = selectVal(evalRhs, rv, lv);
            return !taError_ ? true : (err = taErrorMsg_, false);
        }
        if (ast::isAssignOp(b->op)) {
            if (const auto* idx = ast::exactAs<const ast::IndexAccess*>(b->lhs.get())) {
                if (!taState_ || idx->optional || idx->isFieldDefine || !idx->object || !idx->index) {
                    err = "unsupported indexed assignment in JS->IL TV";
                    return false;
                }
                if (b->op == ast::BinaryOp::LogicalAndAssign || b->op == ast::BinaryOp::LogicalOrAssign ||
                    b->op == ast::BinaryOp::NullishAssign) {
                    err = "logical assignment to TypedArray element unsupported in JS->IL TV";
                    return false;
                }
                JsSymVal ov, iv;
                if (!evalExpr(*idx->object, guard, ov, err)) return false;
                if (ov.taSlot < 0 || static_cast<size_t>(ov.taSlot) >= taState_->buffers.size()) {
                    err = "indexed assignment receiver must be a certified TypedArray in JS->IL TV";
                    return false;
                }
                if (!evalExpr(*idx->index, guard, iv, err)) return false;
                if (!rejectIfTa(iv, "index operand", err)) return false;
                if (b->op == ast::BinaryOp::Assign) {
                    JsSymVal rv;
                    if (!evalExpr(*b->rhs, guard, rv, err)) return false;
                    if (!rejectIfTa(rv, "TypedArray element store", err)) return false;
                    taState_->writeElementF64(ctx_, static_cast<size_t>(ov.taSlot), iv.val, iv.kind,
                                              rv.val, rv.kind, guard);
                    out = rv;
                    return true;
                }
                const JsSymVal lv = makeNum(taState_->readElementF64(
                    ctx_, static_cast<size_t>(ov.taSlot), iv.val, iv.kind, guard));
                JsSymVal rv, computed;
                if (!evalExpr(*b->rhs, guard, rv, err)) return false;
                if (!rejectIfTa(rv, "TypedArray element compound assignment", err)) return false;
                if (!evalBinaryOp(ast::compoundAssignBase(b->op), lv, rv, computed, err)) return false;
                taState_->writeElementF64(ctx_, static_cast<size_t>(ov.taSlot), iv.val, iv.kind,
                                          computed.val, computed.kind, guard);
                out = computed;
                return true;
            }
            const auto* target = ast::exactAs<const ast::Ident*>(b->lhs.get());
            if (!target) { err = "non-identifier assignment target unsupported in JS->IL TV"; return false; }
            BindingSlot* slot = lookupBinding(target->name);
            if (!slot || slot->isConst) {
                err = "assignment to unknown or const binding '" + target->name + "' unsupported";
                return false;
            }
            if (!checkInitialized(target->name, *slot, guard, err)) return false;
            if (b->op == ast::BinaryOp::Assign) {
                JsSymVal rv;
                if (!evalExpr(*b->rhs, guard, rv, err)) return false;
                slot = lookupBinding(target->name);
                slot->value = selectVal(guard, rv, slot->value);
                out = rv;
                return true;
            }
            if (b->op == ast::BinaryOp::LogicalAndAssign || b->op == ast::BinaryOp::LogicalOrAssign ||
                b->op == ast::BinaryOp::NullishAssign) {
                const JsSymVal lv = slot->value;
                if (!rejectIfTa(lv, "logical assignment", err)) return false;
                BVNodeId takeRhs = (b->op == ast::BinaryOp::LogicalAndAssign) ? toBoolean(lv)
                                 : (b->op == ast::BinaryOp::LogicalOrAssign)  ? bNot(toBoolean(lv))
                                 : bOr(ctx_.make_binary(BVOp::Eq, lv.kind, kNull_, 1),
                                       ctx_.make_binary(BVOp::Eq, lv.kind, kUndef_, 1));
                auto pre = snapshotScopes();
                auto preTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
                JsSymVal rv;
                if (!evalExpr(*b->rhs, bAnd(guard, takeRhs), rv, err)) return false;
                if (!rejectIfTa(rv, "logical assignment", err)) return false;
                auto rhsScopes = snapshotScopes();
                auto rhsTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
                mergeScopes(takeRhs, rhsScopes, pre);
                if (taState_) taState_->mergeElems(ctx_, takeRhs, rhsTa, preTa);
                slot = lookupBinding(target->name);
                JsSymVal merged = selectVal(takeRhs, rv, lv);
                slot->value = selectVal(bAnd(guard, takeRhs), rv, slot->value);
                out = merged;
                return !taError_ ? true : (err = taErrorMsg_, false);
            }
            const JsSymVal lv = slot->value;
            JsSymVal rv, computed;
            if (!evalExpr(*b->rhs, guard, rv, err)) return false;
            if (!evalBinaryOp(ast::compoundAssignBase(b->op), lv, rv, computed, err)) return false;
            slot = lookupBinding(target->name);
            slot->value = selectVal(guard, computed, slot->value);
            out = computed;
            return true;
        }
        JsSymVal lv, rv;
        if (!evalExpr(*b->lhs, guard, lv, err)) return false;
        if (!evalExpr(*b->rhs, guard, rv, err)) return false;
        return evalBinaryOp(b->op, lv, rv, out, err);
    }
    if (const auto* call = ast::exactAs<const ast::Call*>(&expr)) {
        if (call->optional || call->isObjectRest || !call->callee) {
            err = "optional or synthetic call unsupported in JS->IL TV";
            return false;
        }
        std::vector<JsSymVal> evalArgs;
        evalArgs.reserve(call->args.size());
        for (const auto& ap : call->args) {
            if (!ap || ast::exactAs<const ast::SpreadElement*>(ap.get())) {
                err = "spread call argument unsupported in JS->IL TV";
                return false;
            }
            JsSymVal av;
            if (!evalExpr(*ap, guard, av, err)) return false;
            evalArgs.push_back(av);
        }
        if (const auto* mem = ast::exactAs<const ast::MemberAccess*>(call->callee.get())) {
            if (mem->optional || mem->isPrivate || !mem->object) {
                err = "optional or private member call unsupported in JS->IL TV";
                return false;
            }
            if (const auto* objId = ast::exactAs<const ast::Ident*>(mem->object.get())) {
                if (objId->name == "Math") {
                    if (lookupBinding("Math") != nullptr ||
                        shadowedTopLevel_.count("Math") ||
                        topLevelFns_.count("Math") ||
                        topLevelMayMutateGlobals_) {
                        err = "shadowed or potentially mutated global Math unsupported in JS->IL TV";
                        return false;
                    }
                    return evalMathIntrinsic(mem->property, evalArgs, out, err);
                }
            }
            err = "unsupported method call in pure JS->IL TV";
            return false;
        }
        if (const auto* fnId = ast::exactAs<const ast::Ident*>(call->callee.get())) {
            if (lookupBinding(fnId->name) != nullptr ||
                shadowedTopLevel_.count(fnId->name) ||
                ambiguousTopLevelFns_.count(fnId->name) ||
                topLevelMayMutateGlobals_) {
                err = "shadowed, ambiguous, or mutable callee '" + fnId->name + "' unsupported in JS->IL TV";
                return false;
            }
            auto it = topLevelFns_.find(fnId->name);
            if (it != topLevelFns_.end() && it->second) {
                return evalHelperCall(*it->second, evalArgs, guard, out, err);
            }
            err = "unresolved callee '" + fnId->name + "' unsupported in pure JS->IL TV";
            return false;
        }
        err = "dynamic or indirect call expression unsupported in pure JS->IL TV";
        return false;
    }
    err = "unsupported JS AST expression in pure JS->IL TV";
    return false;
}

bool JsAstSymExec::execStmtList(const std::vector<ast::StmtPtr>& stmts,
                                BVNodeId& alive, BVNodeId* brokeFlag,
                                BVNodeId* contFlag, std::string& err) {
    for (const auto& sp : stmts) {
        if (!sp) continue;
        if (alive == zero1_) break;
        if (!execStmt(*sp, alive, brokeFlag, contFlag, err)) return false;
    }
    return true;
}

bool JsAstSymExec::execStmt(const ast::Stmt& stmt, BVNodeId& alive,
                            BVNodeId* brokeFlag, BVNodeId* contFlag, std::string& err) {
    if (const auto* blk = ast::exactAs<const ast::BlockStmt*>(&stmt)) {
        scopes_.push_back({});
        if (!preinstantiateStmts(blk->stmts, err)) { scopes_.pop_back(); return false; }
        const bool ok = execStmtList(blk->stmts, alive, brokeFlag, contFlag, err);
        scopes_.pop_back();
        return ok;
    }
    if (const auto* vd = ast::exactAs<const ast::VarDecl*>(&stmt)) {
        if (vd->isVar || vd->isUsing || vd->isAwaitUsing || vd->pattern || vd->name.empty()) {
            err = "var/using/destructuring declarations unsupported in JS->IL TV";
            return false;
        }
        auto it = scopes_.back().bindings.find(vd->name);
        if (it == scopes_.back().bindings.end()) {
            err = "internal error: lexical binding '" + vd->name + "' was not pre-instantiated";
            return false;
        }
        JsSymVal initVal = makeUndef();
        if (vd->init && !evalExpr(*vd->init, alive, initVal, err)) return false;
        // Re-lookup after evalExpr in case scopes_ was reassigned during branch merging.
        BindingSlot& slot = scopes_.back().bindings.at(vd->name);
        // When uninitialized before this declaration, any path with !alive cannot
        // observe slot.value without tripping checkInitialized (TDZ fail-closed),
        // so assigning initVal directly preserves constant value kinds across branches.
        slot.value = (slot.initialized == zero1_) ? initVal : selectVal(alive, initVal, slot.value);
        slot.initialized = bOr(slot.initialized, alive);
        return true;
    }
    if (const auto* es = ast::exactAs<const ast::ExprStmt*>(&stmt)) {
        if (!es->expr) return true;
        JsSymVal ignored;
        return evalExpr(*es->expr, alive, ignored, err);
    }
    if (const auto* ret = ast::exactAs<const ast::ReturnStmt*>(&stmt)) {
        JsSymVal rv = makeUndef();
        if (ret->value && !evalExpr(*ret->value, alive, rv, err)) return false;
        if (!rejectIfTa(rv, "return value", err)) return false;
        retVal_ = selectVal(bAnd(alive, bNot(hasReturned_)), rv, retVal_);
        hasReturned_ = bOr(hasReturned_, alive);
        alive = zero1_;
        return true;
    }
    if (const auto* brk = ast::exactAs<const ast::BreakStmt*>(&stmt)) {
        if (!brk->label.empty() || !brokeFlag) {
            err = "labeled or misplaced break unsupported in JS->IL TV";
            return false;
        }
        *brokeFlag = bOr(*brokeFlag, alive);
        alive = zero1_;
        return true;
    }
    if (const auto* cont = ast::exactAs<const ast::ContinueStmt*>(&stmt)) {
        if (!cont->label.empty() || !contFlag) {
            err = "labeled or misplaced continue unsupported in JS->IL TV";
            return false;
        }
        *contFlag = bOr(*contFlag, alive);
        alive = zero1_;
        return true;
    }
    if (const auto* ifs = ast::exactAs<const ast::IfStmt*>(&stmt)) {
        JsSymVal cv;
        if (!evalExpr(*ifs->condition, alive, cv, err)) return false;
        if (!rejectIfTa(cv, "if condition", err)) return false;
        BVNodeId c1 = toBoolean(cv);
        auto pre = snapshotScopes();
        auto preTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
        BVNodeId thenAlive = bAnd(alive, c1);
        BVNodeId elseAlive = bAnd(alive, bNot(c1));
        scopes_.push_back({});
        if (!preinstantiateStmts(ifs->thenBody, err) ||
            !execStmtList(ifs->thenBody, thenAlive, brokeFlag, contFlag, err)) return false;
        scopes_.pop_back();
        auto thenScopes = snapshotScopes();
        auto thenTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
        scopes_ = pre;
        if (taState_) taState_->restoreElems(preTa);
        scopes_.push_back({});
        if (!preinstantiateStmts(ifs->elseBody, err) ||
            !execStmtList(ifs->elseBody, elseAlive, brokeFlag, contFlag, err)) return false;
        scopes_.pop_back();
        auto elseScopes = snapshotScopes();
        auto elseTa = taState_ ? taState_->snapshotElems() : std::vector<std::vector<BVNodeId>>{};
        mergeScopes(c1, thenScopes, elseScopes);
        if (taState_) taState_->mergeElems(ctx_, c1, thenTa, elseTa);
        alive = bOr(thenAlive, elseAlive);
        return !taError_ ? true : (err = taErrorMsg_, false);
    }
    if (const auto* sw = ast::exactAs<const ast::SwitchStmt*>(&stmt)) {
        JsSymVal disc;
        if (!evalExpr(*sw->discriminant, alive, disc, err)) return false;
        if (!rejectIfTa(disc, "switch discriminant", err)) return false;
        scopes_.push_back({});
        if (!preinstantiateSwitch(sw->cases, err)) { scopes_.pop_back(); return false; }
        const size_t n = sw->cases.size();
        size_t defaultIdx = n;
        std::vector<BVNodeId> matchCase(n, zero1_);
        BVNodeId anyMatched = zero1_;
        for (size_t i = 0; i < n; ++i) {
            if (!sw->cases[i].test) { defaultIdx = i; continue; }
            JsSymVal tv;
            if (!evalExpr(*sw->cases[i].test, bAnd(alive, bNot(anyMatched)), tv, err)) {
                scopes_.pop_back();
                return false;
            }
            if (!rejectIfTa(tv, "switch case", err)) { scopes_.pop_back(); return false; }
            BVNodeId eq = bAnd(bNot(anyMatched), strictEq(disc, tv));
            matchCase[i] = eq;
            anyMatched = bOr(anyMatched, eq);
        }
        if (defaultIdx < n) { matchCase[defaultIdx] = bNot(anyMatched); anyMatched = one1_; }
        BVNodeId swBroke = zero1_, falling = zero1_;
        for (size_t i = 0; i < n; ++i) {
            BVNodeId active = bOr(falling, bAnd(alive, matchCase[i]));
            if (!execStmtList(sw->cases[i].body, active, &swBroke, contFlag, err)) {
                scopes_.pop_back();
                return false;
            }
            falling = active;
        }
        scopes_.pop_back();
        alive = bOr(bOr(bAnd(alive, bNot(anyMatched)), swBroke), falling);
        return true;
    }
    if (const auto* wh = ast::exactAs<const ast::WhileStmt*>(&stmt)) {
        return execBoundedLoop(nullptr, wh->condition.get(), nullptr, wh->body, false, alive, err);
    }
    if (const auto* dw = ast::exactAs<const ast::DoWhileStmt*>(&stmt)) {
        return execBoundedLoop(nullptr, dw->condition.get(), nullptr, dw->body, true, alive, err);
    }
    if (const auto* fr = ast::exactAs<const ast::ForStmt*>(&stmt)) {
        scopes_.push_back({});
        const bool ok = execBoundedLoop(&fr->init, fr->condition.get(), fr->update.get(), fr->body, false, alive, err);
        scopes_.pop_back();
        return ok;
    }
    err = "unsupported JS AST statement in pure JS->IL TV";
    return false;
}

bool JsAstSymExec::execBoundedLoop(const std::vector<ast::StmtPtr>* initStmts,
                                   const ast::Expr* condExpr, const ast::Expr* updateExpr,
                                   const std::vector<ast::StmtPtr>& body, bool isDoWhile,
                                   BVNodeId& alive, std::string& err) {
    if (initStmts) {
        if (!preinstantiateStmts(*initStmts, err)) return false;
        for (const auto& s : *initStmts) {
            if (s && !execStmt(*s, alive, nullptr, nullptr, err)) return false;
        }
    }
    BVNodeId loopActive = alive;
    BVNodeId exited = zero1_;
    for (uint32_t iter = 0; iter < loopBound_; ++iter) {
        if (loopActive == zero1_) break;
        if (!isDoWhile && condExpr) {
            JsSymVal cv;
            if (!evalExpr(*condExpr, loopActive, cv, err)) return false;
            if (!rejectIfTa(cv, "loop condition", err)) return false;
            BVNodeId c1 = toBoolean(cv);
            exited = bOr(exited, bAnd(loopActive, bNot(c1)));
            loopActive = bAnd(loopActive, c1);
            if (loopActive == zero1_) break;
        }
        BVNodeId broke = zero1_, cont = zero1_, bodyAlive = loopActive;
        scopes_.push_back({});
        if (!preinstantiateStmts(body, err) ||
            !execStmtList(body, bodyAlive, &broke, &cont, err)) {
            scopes_.pop_back();
            return false;
        }
        scopes_.pop_back();
        exited = bOr(exited, broke);
        loopActive = bOr(bodyAlive, cont);
        if (updateExpr && loopActive != zero1_) {
            JsSymVal ignored;
            if (!evalExpr(*updateExpr, loopActive, ignored, err)) return false;
        }
        if (isDoWhile && condExpr && loopActive != zero1_) {
            JsSymVal cv;
            if (!evalExpr(*condExpr, loopActive, cv, err)) return false;
            if (!rejectIfTa(cv, "loop condition", err)) return false;
            BVNodeId c1 = toBoolean(cv);
            exited = bOr(exited, bAnd(loopActive, bNot(c1)));
            loopActive = bAnd(loopActive, c1);
        }
    }
    if (loopActive != zero1_) {
        if (!isDoWhile && condExpr) {
            JsSymVal cv;
            if (!evalExpr(*condExpr, loopActive, cv, err)) return false;
            if (!rejectIfTa(cv, "loop condition", err)) return false;
            BVNodeId c1 = toBoolean(cv);
            exited = bOr(exited, bAnd(loopActive, bNot(c1)));
            exceeded_ = bOr(exceeded_, bAnd(loopActive, c1));
        } else {
            exceeded_ = bOr(exceeded_, loopActive);
        }
    }
    alive = exited;
    return true;
}

}  // namespace bronze::check::js_il_detail
