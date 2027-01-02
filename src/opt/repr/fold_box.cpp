// Rules 1 and 5: an operation whose dynamic operand is `box.<t> %x` with %x
// typed is answered from %x.
//
// Each rewrite, and why it is exact:
//   tag tests        the box's tags are fixed by its type (encoding.h
//                    `boxedForm`); `is.i32` of a double box is decided only
//                    when the double is exactly an int32 (rewrite.h
//                    `exactInt32`) or a constant that is not.
//   unbox.i32.unchecked (box.i32 x)            -> x
//   unbox.i32.unchecked (box.f64 y)            -> the int32 under y: legal only
//                    where `is.i32` held, i.e. y is an integral int32 double,
//                    and `to.int32 y` (7.1.6) is the identity on those; it is
//                    total and pure, so it no longer needs the licence.
//   unbox.f64.unchecked (box.f64 y)            -> y
//   unbox.f64.unchecked (box.i32 x)            -> i32.to_f64 x, as the
//                    encoding says that unbox reads an int32's box.
//   unbox.f64 (checked: ToNumber) of a Number  -> the Number as f64.
//   unbox.i32 (checked) of box.i32 x           -> x.
//   unbox.bool (ToBoolean, 7.1.2)              -> b for a Boolean, `num.truthy`
//                    for a double (false at +-0 and NaN), `cmp.ne x, 0` for an
//                    int32 (no NaN, no -0).
//   to.numeric of a Number                     -> the operand itself (7.1.3
//                    returns a Number unchanged).
//   to.property_key of a value no Object can be -> the value.
//   to.int32 (boxed) of a Number or Boolean    -> to.int32 of the typed value:
//                    7.1.6 step 1 is ToNumber, a machine conversion there.
//   strict.eq / loose.eq of two Numbers        -> cmp.eq (Number::equal is the
//                    IEEE compare: NaN unequal, +0 equal to -0); of two
//                    Booleans -> cmp.eq on bool; strict.eq of a Boolean and a
//                    Number -> false (different types).
//   rel.* of two Numbers                       -> cmp.* (13.10.1 IsLessThan on
//                    Numbers; cmp.* answers false at NaN as 13.10 does).
// Mixed i32/f64 compare operands meet as f64 through `i32.to_f64`, which is
// exact.
//   cmp.* on f64 operands that are each exactly an int32 (rewrite.h
//   exactInt32: `i32.to_f64 x` or an int32 constant) -> cmp.* on the
//                    int32s: the conversion is exact and keeps order, so the
//                    double compare and the int32 one agree on every input.
//
// A replaced instruction is deleted explicitly rather than left to dead code:
// a checked unbox or a boxed conversion calls unknown code by the effect
// table, which no dead-code pass may delete, though on a Number it does
// nothing.

#include <algorithm>
#include <cassert>
#include <cmath>
#include <optional>

#include "abi/bronze_abi.h"
#include "il/effects.h"
#include "opt/core/cfg.h"
#include "opt/core/uses.h"
#include "opt/redundancy/fold.h"
#include "opt/redundancy/index_facts.h"
#include "opt/repr/encoding.h"
#include "opt/repr/phases.h"
#include "opt/repr/rewrite.h"

namespace bronze::opt::repr {

namespace {

using il::Op;
using il::Type;

bool isNumeric(Type t) { return t == Type::I32 || t == Type::F64; }

// `lhs >>> k` with constant (k & 31) >= 1 produces an integer in [0, 2^31 - 1],
// which is always an exact non-negative Int32.
bool isUShrInt32(const il::Function& fn, const DefUse& defs, ValueId v) {
    const il::Instruction* d = defs.defInstIs(fn, v, Op::UShr);
    if (d == nullptr || d->operands.size() != 2 || d->type != Type::F64) return false;
    const ValueId sh = d->operands[1];
    if (const il::Instruction* c = defs.defInstIs(fn, sh, Op::ConstI32)) {
        return (static_cast<uint32_t>(c->immI32) & 31u) >= 1u;
    }
    if (const std::optional<double> f = constF64(fn, defs, sh)) {
        return std::isfinite(*f) && *f >= 1.0 && *f <= 31.0 && *f == std::trunc(*f);
    }
    return false;
}

std::vector<uint8_t> exitOnlyBlocks(const il::Function& fn, const Cfg& cfg) {
    std::vector<uint8_t> exit(fn.blocks.size(), 0);
    const std::vector<BlockId>& rpo = cfg.rpo();
    for (bool changed = true; changed;) {
        changed = false;
        for (auto it = rpo.rbegin(); it != rpo.rend(); ++it) {
            const BlockId b = *it;
            if (exit[b]) continue;
            const il::Block& block = fn.blocks[b];
            if (block.instructions.empty()) continue;
            const il::Instruction& term = block.instructions.back();
            bool now = term.op == Op::Leave;
            if (!now && block.cold && (term.op == Op::Jump || term.op == Op::Branch)) {
                const auto& s = cfg.succs(b);
                now = !s.empty() && std::all_of(s.begin(), s.end(), [&](BlockId succ) { return exit[succ] != 0; });
            }
            if (now) {
                exit[b] = 1;
                changed = true;
            }
        }
    }
    return exit;
}

class BoxFolder {
public:
    explicit BoxFolder(PhaseContext& ctx)
        : ctx_(ctx), fn_(ctx.fn), defs_(ctx.fn), repl_(ctx.fn.valueCount, kNoValue) {}

    bool run();

private:
    ValueId resolve(ValueId v) const {
        while (v < repl_.size() && repl_[v] != kNoValue) v = repl_[v];
        return v;
    }
    std::optional<BoxSource> source(ValueId v) const { return boxSource(fn_, defs_, v); }
    // A value that is never an Object: a boxed typed one, or what an operator
    // or a conversion gives.
    bool isPrimitiveKey(ValueId v) const {
        if (source(v)) return true;
        const il::Instruction* d = defs_.defInst(fn_, v);
        if (d == nullptr) return false;
        switch (d->op) {
            case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Pow:
            case Op::Neg: case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::BitNot:
            case Op::Shl: case Op::Shr: case Op::UShr: case Op::ToNumeric: case Op::NumericStep:
            case Op::ToPropertyKey: case Op::ToStr: case Op::TypeOf: case Op::ConcatEnd:
            case Op::ConcatN: case Op::ConstBigInt: case Op::ConstNull: case Op::ConstUndefined:
                return true;
            default:
                return false;
        }
    }

    void visit(BlockId b, size_t i);
    // The instruction at (b, i) computes `by`; it goes.
    void replaceBy(BlockId b, size_t i, ValueId by);

    bool foldTest(il::Instruction& inst, const BoxSource& s);
    bool foldUnboxI32(BlockId b, size_t i, const BoxSource& s);
    bool foldUnboxF64(BlockId b, size_t i, const BoxSource& s);
    bool foldCheckedUnbox(BlockId b, size_t i, const BoxSource& s);
    bool foldToInt32(BlockId b, size_t i, const BoxSource& s);
    bool foldEquality(BlockId b, size_t i, const BoxSource& l, const BoxSource& r);
    bool foldRelational(BlockId b, size_t i, const BoxSource& l, const BoxSource& r);
    bool narrowCompare(BlockId b, size_t i);
    ValueId asF64(BlockId b, size_t i, const BoxSource& s);
    ValueId asExactInt32(BlockId b, size_t i, const BoxSource& s, bool& isConst);
    bool foldUint32LoadToInt32(ValueId f64Load);
    bool isStringIndexInBounds(BlockId b, ValueId str, ValueId idx) const;
    bool foldMethodApplyArrayLiteral(BlockId b, size_t i);

    PhaseContext& ctx_;
    il::Function& fn_;
    const DefUse defs_;
    const Cfg* cfg_ = nullptr;
    const DomTree* dom_ = nullptr;
    const redundancy::IndexFacts* indexFacts_ = nullptr;
    std::vector<uint8_t> exit_;
    std::vector<ValueId> repl_;
    EditPlan edits_;
    bool changed_ = false;
};

bool BoxFolder::run() {
    const Cfg cfg(fn_);
    const DomTree dom(cfg);
    const redundancy::IndexFacts indexFacts(fn_, cfg, dom, defs_);
    cfg_ = &cfg;
    dom_ = &dom;
    indexFacts_ = &indexFacts;
    exit_ = exitOnlyBlocks(fn_, cfg);
    // Reverse postorder: a box is seen before the uses it dominates, so a
    // chain of identities resolves in one walk. Back-edge uses are fixed by
    // the replaceAllUses below.
    for (BlockId b : cfg.rpo()) {
        const size_t n = fn_.blocks[b].instructions.size();
        for (size_t i = 0; i < n; ++i) visit(b, i);
    }
    cfg_ = nullptr;
    dom_ = nullptr;
    indexFacts_ = nullptr;
    exit_.clear();
    if (!changed_) return false;
    replaceAllUses(fn_, repl_);
    edits_.apply(fn_);
    return true;
}

bool BoxFolder::foldMethodApplyArrayLiteral(BlockId b, size_t i) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (inst.type != Type::Dynamic || inst.operands.size() != 3) return false;
    if (inst.keyIndex >= ctx_.module.keyConstants.size() ||
        ctx_.module.keyConstants[inst.keyIndex] != "apply") {
        return false;
    }
    const ValueId recv = inst.operands[0];
    const ValueId thisArg = inst.operands[1];
    const ValueId argArr = inst.operands[2];
    if (recv >= defs_.valueCount() || thisArg >= defs_.valueCount() || argArr >= defs_.valueCount()) return false;
    if (defs_.type(recv) != Type::Dynamic || defs_.type(thisArg) != Type::Dynamic ||
        defs_.type(argArr) != Type::Dynamic) {
        return false;
    }
    const il::Instruction* arr = defs_.defInstIs(fn_, argArr, Op::ArrayLiteral);
    if (arr == nullptr || arr->operands.size() > 16) return false;
    for (ValueId elem : arr->operands) {
        const ValueId re = resolve(elem);
        if (re >= defs_.valueCount() || defs_.type(re) != Type::Dynamic) return false;
    }
    bool sawSelf = false;
    for (const UseSite& u : defs_.uses(argArr)) {
        if (!cfg_->reachable(u.block)) continue;
        if (u.kind == UseSite::Kind::Operand && u.block == b && u.inst == i && u.slot == 2) {
            if (sawSelf) return false;
            sawSelf = true;
            continue;
        }
        if (u.block < exit_.size() && exit_[u.block] != 0 && u.kind == UseSite::Kind::Operand) {
            const il::Instruction& eu = fn_.blocks[u.block].instructions[u.inst];
            if (eu.op == Op::Leave || eu.op == Op::ResumeCall) continue;
        }
        return false;
    }
    if (!sawSelf) return false;

    il::Instruction cF64;
    cF64.op = Op::ConstF64;
    cF64.type = Type::F64;
    cF64.result = newValue(fn_);
    cF64.immF64 = static_cast<double>(arr->operands.size());
    cF64.span = inst.span;
    cF64.inlineScope = inst.inlineScope;
    const ValueId cntF64 = cF64.result;
    edits_.insertBefore(b, i, std::move(cF64));
    il::Instruction cBox = makeBox(fn_, cntF64, Type::F64, inst.span, inst.inlineScope);
    const ValueId cntBox = cBox.result;
    edits_.insertBefore(b, i, std::move(cBox));

    inst.op = Op::ApplyArgs;
    std::vector<ValueId> newOps;
    newOps.reserve(3 + arr->operands.size());
    newOps.push_back(recv);
    newOps.push_back(thisArg);
    newOps.push_back(cntBox);
    for (ValueId elem : arr->operands) newOps.push_back(resolve(elem));
    inst.operands = std::move(newOps);
    ++ctx_.stats.conversionsFolded;
    changed_ = true;
    return true;
}

bool BoxFolder::isStringIndexInBounds(BlockId b, ValueId str, ValueId idx) const {
    if (defs_.type(idx) != Type::I32 || cfg_ == nullptr || dom_ == nullptr || indexFacts_ == nullptr) return false;
    auto isLenOfStr = [&](ValueId n) -> bool {
        const il::Instruction* sl = defs_.defInstIs(fn_, n, Op::StringLength);
        return sl != nullptr && sl->operands.size() == 1 && resolve(sl->operands[0]) == str;
    };
    for (ValueId lim : indexFacts_->limitsAt(b, idx)) {
        if (isLenOfStr(lim)) return true;
    }
    for (BlockId a = b; a != kNoBlock && a < fn_.blocks.size(); a = dom_->idom(a)) {
        if (cfg_->inEdges(a).size() != 1) continue;
        const Edge& e = cfg_->inEdges(a)[0];
        if (e.kind != EdgeKind::BranchThen) continue;
        const il::Instruction& term = fn_.blocks[e.from].instructions.back();
        if (term.op != Op::Branch || term.operands.empty() || term.target.block == term.elseTarget.block) continue;
        const il::Instruction* ib = defs_.defInstIs(fn_, term.operands[0], Op::InBounds);
        if (ib != nullptr && ib->operands.size() == 2 && resolve(ib->operands[0]) == idx &&
            isLenOfStr(ib->operands[1])) {
            return true;
        }
    }
    return false;
}

void BoxFolder::replaceBy(BlockId b, size_t i, ValueId by) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    assert(inst.result != kNoValue && by != inst.result);
    assert(defs_.type(by) == inst.type);
    repl_[inst.result] = by;
    fn_.noteReplaced(inst.result, by);
    edits_.remove(b, i);
    changed_ = true;
}

void BoxFolder::visit(BlockId b, size_t i) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    for (ValueId& v : inst.operands) v = resolve(v);
    for (ValueId& v : inst.target.args) v = resolve(v);
    for (ValueId& v : inst.elseTarget.args) v = resolve(v);
    if (inst.result == kNoValue || inst.operands.empty()) return;
    const std::optional<BoxSource> s = source(inst.operands[0]);

    switch (inst.op) {
        case Op::Box:
            if (inst.boxType == Type::F64 && inst.operands.size() == 1) {
                if (const il::Instruction* d = defs_.defInstIs(fn_, inst.operands[0], Op::I32ToF64);
                    d != nullptr && d->operands.size() == 1 && defs_.type(d->operands[0]) == Type::I32) {
                    inst.operands[0] = resolve(d->operands[0]);
                    inst.boxType = Type::I32;
                    ++ctx_.stats.conversionsFolded;
                    changed_ = true;
                }
            }
            return;
        case Op::IsI32:
            if (s && inst.operands.size() == 1) {
                if (foldTest(inst, *s)) {
                    ++ctx_.stats.testsFolded;
                    changed_ = true;
                } else if (s->type == Type::F64) {
                    inst.operands[0] = s->value;
                    ++ctx_.stats.conversionsFolded;
                    changed_ = true;
                }
            } else if (!s && inst.operands.size() == 1 && defs_.type(inst.operands[0]) == Type::F64) {
                if (exactInt32(fn_, defs_, inst.operands[0]) || isUShrInt32(fn_, defs_, inst.operands[0])) {
                    redundancy::makeBoolConstant(inst, true);
                    ++ctx_.stats.testsFolded;
                    changed_ = true;
                } else if (const std::optional<double> c = constF64(fn_, defs_, inst.operands[0])) {
                    redundancy::makeBoolConstant(inst, isInt32Double(*c));
                    ++ctx_.stats.testsFolded;
                    changed_ = true;
                }
            }
            return;
        case Op::IsNumber:
        case Op::IsObject:
        case Op::IsNullish:
        case Op::IsHole:
        case Op::IsUninit:
            if (s && inst.operands.size() == 1 && foldTest(inst, *s)) {
                ++ctx_.stats.testsFolded;
                changed_ = true;
            }
            return;
        case Op::UShr:
            if (inst.type == Type::F64 && inst.operands.size() == 2 &&
                defs_.type(inst.operands[0]) == Type::I32 && defs_.type(inst.operands[1]) == Type::I32 &&
                isUShrInt32(fn_, defs_, inst.result)) {
                const ValueId narrow = newValue(fn_);
                il::Instruction ushrI32;
                ushrI32.op = Op::UShr;
                ushrI32.type = Type::I32;
                ushrI32.result = narrow;
                ushrI32.operands = inst.operands;
                ushrI32.span = inst.span;
                ushrI32.inlineScope = inst.inlineScope;
                edits_.insertBefore(b, i, std::move(ushrI32));
                rewriteInPlace(inst, Op::I32ToF64, {narrow});
                ++ctx_.stats.conversionsFolded;
                changed_ = true;
            }
            return;
        case Op::UnboxI32:
            if (s && foldUnboxI32(b, i, *s)) {
                ++ctx_.stats.unboxesFolded;
            } else if (!s && inst.type == Type::I32 && inst.operands.size() == 1 &&
                       defs_.type(inst.operands[0]) == Type::F64) {
                if (const std::optional<Int32Source> k = exactInt32(fn_, defs_, inst.operands[0])) {
                    if (!k->isConst) {
                        replaceBy(b, i, k->value);
                    } else {
                        redundancy::makeI32Constant(inst, k->constant);
                        changed_ = true;
                    }
                    ++ctx_.stats.unboxesFolded;
                }
            }
            return;
        case Op::UnboxF64:
            if (s && foldUnboxF64(b, i, *s)) ++ctx_.stats.unboxesFolded;
            return;
        case Op::Unbox:
            if (s && foldCheckedUnbox(b, i, *s)) ++ctx_.stats.conversionsFolded;
            return;
        case Op::ToNumeric:
            if (s && isNumeric(s->type) && inst.type == Type::Dynamic) {
                replaceBy(b, i, inst.operands[0]);
                ++ctx_.stats.conversionsFolded;
            }
            return;
        case Op::ToPropertyKey:
            if (inst.operands.size() == 2 && isPrimitiveKey(inst.operands[1])) {
                replaceBy(b, i, inst.operands[1]);
                ++ctx_.stats.conversionsFolded;
            }
            return;
        case Op::ToInt32:
            if (inst.boxType == Type::F64 && inst.type == Type::I32) {
                // ToInt32 of a double that is an exact int32 is that int32.
                if (const std::optional<Int32Source> k = exactInt32(fn_, defs_, inst.operands[0])) {
                    if (!k->isConst) {
                        replaceBy(b, i, k->value);
                    } else {
                        redundancy::makeI32Constant(inst, k->constant);
                        changed_ = true;
                    }
                    ++ctx_.stats.conversionsFolded;
                } else if (const il::Instruction* u = defs_.defInstIs(fn_, inst.operands[0], Op::UShr);
                           u != nullptr && u->type == Type::F64 && u->operands.size() == 2 &&
                           defs_.type(u->operands[0]) == Type::I32) {
                    const il::Instruction* sh = defs_.defInstIs(fn_, u->operands[1], Op::ConstI32);
                    if (sh != nullptr && (sh->immI32 & 31) == 0) {
                        replaceBy(b, i, resolve(u->operands[0]));
                        ++ctx_.stats.conversionsFolded;
                    }
                } else if (foldUint32LoadToInt32(inst.operands[0])) {
                    ++ctx_.stats.conversionsFolded;
                }
                return;
            }
            if (s && inst.boxType == Type::Dynamic && foldToInt32(b, i, *s)) ++ctx_.stats.conversionsFolded;
            return;
        case Op::CmpLt:
        case Op::CmpGt:
        case Op::CmpLe:
        case Op::CmpGe:
        case Op::CmpEq:
        case Op::CmpNe:
            if (narrowCompare(b, i)) ++ctx_.stats.comparesTyped;
            return;
        case Op::NumTruthy:
            if (inst.operands.size() == 1 && inst.type == Type::Bool &&
                defs_.type(inst.operands[0]) == Type::F64) {
                if (const std::optional<Int32Source> k = exactInt32(fn_, defs_, inst.operands[0])) {
                    if (k->isConst) {
                        redundancy::makeBoolConstant(inst, k->constant != 0);
                    } else {
                        il::Instruction zero = makeConstI32(fn_, 0, inst.span, inst.inlineScope);
                        const ValueId z = zero.result;
                        edits_.insertBefore(b, i, std::move(zero));
                        rewriteInPlace(inst, Op::CmpNe, {k->value, z});
                    }
                    ++ctx_.stats.conversionsFolded;
                    changed_ = true;
                }
            }
            return;
        case Op::StrictEq:
        case Op::LooseEq:
        case Op::RelLt:
        case Op::RelGt:
        case Op::RelLe:
        case Op::RelGe: {
            if (!s || inst.operands.size() != 2 || inst.type != Type::Bool) return;
            const std::optional<BoxSource> r = source(inst.operands[1]);
            if (!r) return;
            const bool done = (inst.op == Op::StrictEq || inst.op == Op::LooseEq)
                                  ? foldEquality(b, i, *s, *r)
                                  : foldRelational(b, i, *s, *r);
            if (done) ++ctx_.stats.comparesTyped;
            return;
        }
        case Op::StringCharCodeAt:
            if (inst.operands.size() == 2 && defs_.type(inst.operands[1]) == Type::F64) {
                if (const std::optional<Int32Source> k = exactInt32(fn_, defs_, inst.operands[1])) {
                    if (!k->isConst) {
                        inst.operands[1] = resolve(k->value);
                    } else {
                        il::Instruction c = makeConstI32(fn_, k->constant, inst.span, inst.inlineScope);
                        const ValueId cid = c.result;
                        edits_.insertBefore(b, i, std::move(c));
                        inst.operands[1] = cid;
                    }
                    ++ctx_.stats.conversionsFolded;
                    changed_ = true;
                }
            }
            if (inst.type == Type::F64 && inst.operands.size() == 2 &&
                defs_.type(inst.operands[1]) == Type::I32 &&
                isStringIndexInBounds(b, inst.operands[0], inst.operands[1])) {
                const ValueId narrow = newValue(fn_);
                il::Instruction ccaI32;
                ccaI32.op = Op::StringCharCodeAt;
                ccaI32.type = Type::I32;
                ccaI32.result = narrow;
                ccaI32.operands = inst.operands;
                ccaI32.span = inst.span;
                ccaI32.inlineScope = inst.inlineScope;
                edits_.insertBefore(b, i, std::move(ccaI32));
                rewriteInPlace(inst, Op::I32ToF64, {narrow});
                ++ctx_.stats.conversionsFolded;
                changed_ = true;
            }
            return;
        case Op::MethodCall:
            foldMethodApplyArrayLiteral(b, i);
            return;
        default:
            return;
    }
}

bool BoxFolder::foldTest(il::Instruction& inst, const BoxSource& s) {
    const std::optional<BoxedForm> form = boxedForm(s.type);
    if (!form || inst.type != Type::Bool) return false;
    std::optional<bool> answer;
    switch (inst.op) {
        case Op::IsI32:
            answer = form->isI32;
            // A double box passes exactly when its value is an int32 Number.
            if (!answer && s.type == Type::F64) {
                if (exactInt32(fn_, defs_, s.value) || isUShrInt32(fn_, defs_, s.value)) {
                    answer = true;
                } else if (const std::optional<double> c = constF64(fn_, defs_, s.value)) {
                    answer = isInt32Double(*c);
                }
            }
            break;
        case Op::IsNumber: answer = form->isNumber; break;
        case Op::IsObject: answer = form->isObject; break;
        case Op::IsNullish: answer = form->isNullish; break;
        case Op::IsHole: answer = form->isHole; break;
        // No box is the uninitialized marker.
        case Op::IsUninit: answer = false; break;
        default: return false;
    }
    if (!answer) return false;
    redundancy::makeBoolConstant(inst, *answer);
    return true;
}

bool BoxFolder::foldUnboxI32(BlockId b, size_t i, const BoxSource& s) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (inst.type != Type::I32) return false;
    if (s.type == Type::I32) {
        replaceBy(b, i, s.value);
        return true;
    }
    if (s.type != Type::F64) return false;
    if (const std::optional<Int32Source> k = exactInt32(fn_, defs_, s.value)) {
        if (!k->isConst) {
            replaceBy(b, i, k->value);
        } else {
            redundancy::makeI32Constant(inst, k->constant);
            changed_ = true;
        }
        return true;
    }
    // Under its `is.i32` licence the double is an integral int32: keep it
    // unchecked on the f64 so lowering emits `trunc_i32(fptosi_i64)` (GVN'd
    // with `is.i32`) with no ToInt32 overflow branch or block split.
    rewriteInPlace(inst, Op::UnboxI32, {s.value});
    changed_ = true;
    return true;
}

bool BoxFolder::foldUnboxF64(BlockId b, size_t i, const BoxSource& s) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (inst.type != Type::F64) return false;
    if (s.type == Type::F64) {
        replaceBy(b, i, s.value);
        return true;
    }
    const std::optional<BoxedForm> form = boxedForm(s.type);
    if (s.type == Type::I32 && form && form->unboxF64ReadsValue) {
        rewriteInPlace(inst, Op::I32ToF64, {s.value});
        changed_ = true;
        return true;
    }
    return false;
}

bool BoxFolder::foldCheckedUnbox(BlockId b, size_t i, const BoxSource& s) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (inst.type == s.type && s.type != Type::Str) {
        // ToNumber of a Number, ToBoolean of a Boolean, the int32 of an int32.
        replaceBy(b, i, s.value);
        return true;
    }
    switch (inst.type) {
        case Type::F64:
            if (s.type != Type::I32) return false;
            rewriteInPlace(inst, Op::I32ToF64, {s.value});
            changed_ = true;
            return true;
        case Type::Bool:
            if (s.type == Type::F64) {
                rewriteInPlace(inst, Op::NumTruthy, {s.value});
                changed_ = true;
                return true;
            }
            if (s.type == Type::I32) {
                il::Instruction zero = makeConstI32(fn_, 0, inst.span, inst.inlineScope);
                const ValueId z = zero.result;
                edits_.insertBefore(b, i, std::move(zero));
                rewriteInPlace(inst, Op::CmpNe, {s.value, z});
                changed_ = true;
                return true;
            }
            return false;
        default:
            return false;
    }
}

bool BoxFolder::foldToInt32(BlockId b, size_t i, const BoxSource& s) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (inst.type != Type::I32) return false;
    switch (s.type) {
        case Type::I32:
            replaceBy(b, i, s.value);
            return true;
        case Type::F64:
        case Type::Bool:
            // The typed forms are machine conversions; ToNumber(true) is 1.
            rewriteInPlace(inst, Op::ToInt32, {s.value}, s.type);
            changed_ = true;
            return true;
        default:
            return false;
    }
}

ValueId BoxFolder::asF64(BlockId b, size_t i, const BoxSource& s) {
    if (s.type == Type::F64) return s.value;
    assert(s.type == Type::I32);
    const il::Instruction& site = fn_.blocks[b].instructions[i];
    il::Instruction conv = makeI32ToF64(fn_, s.value, site.span, site.inlineScope);
    const ValueId v = conv.result;
    edits_.insertBefore(b, i, std::move(conv));
    return v;
}

ValueId BoxFolder::asExactInt32(BlockId b, size_t i, const BoxSource& s, bool& isConst) {
    isConst = false;
    if (s.type == Type::I32) return s.value;
    if (s.type != Type::F64) return kNoValue;
    const std::optional<Int32Source> k = exactInt32(fn_, defs_, s.value);
    if (!k) return kNoValue;
    if (!k->isConst) return k->value;
    isConst = true;
    const il::Instruction& site = fn_.blocks[b].instructions[i];
    il::Instruction c = makeConstI32(fn_, k->constant, site.span, site.inlineScope);
    const ValueId v = c.result;
    edits_.insertBefore(b, i, std::move(c));
    return v;
}

bool BoxFolder::foldUint32LoadToInt32(ValueId f64Load) {
    const il::Instruction* d = defs_.defInstIs(fn_, f64Load, Op::TypedLoad);
    if (!d || d->type != Type::F64 || d->immI32 != BRONZE_ABI_TA_KIND_UINT32 || d->operands.size() != 2) {
        return false;
    }
    const DefSite& site = defs_.def(f64Load);
    if (site.kind != DefSite::Kind::Instruction) return false;

    il::Instruction rawLoad;
    rawLoad.op = Op::TypedLoad;
    rawLoad.type = Type::I32;
    const ValueId rawVal = newValue(fn_);
    rawLoad.result = rawVal;
    rawLoad.operands = {resolve(d->operands[0]), resolve(d->operands[1])};
    rawLoad.immI32 = BRONZE_ABI_TA_KIND_INT32;
    rawLoad.span = d->span;
    rawLoad.inlineScope = d->inlineScope;

    il::Instruction zero = makeConstI32(fn_, 0, d->span, d->inlineScope);
    const ValueId zeroVal = zero.result;

    edits_.insertBefore(site.block, site.index, std::move(rawLoad));
    edits_.insertBefore(site.block, site.index, std::move(zero));

    // Preserve `f64Load` (uint32 value as f64) for any non-truncating / exit
    // uses via `ushr rawVal, 0` without emitting a duplicate memory load; the
    // next round folds `to.int32(ushr(rawVal, 0)) -> rawVal`.
    il::Instruction& defInst = fn_.blocks[site.block].instructions[site.index];
    rewriteInPlace(defInst, Op::UShr, {rawVal, zeroVal});
    changed_ = true;
    return true;
}

bool BoxFolder::foldEquality(BlockId b, size_t i, const BoxSource& l, const BoxSource& r) {
    il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (isNumeric(l.type) && isNumeric(r.type)) {
        if (l.type == r.type) {
            rewriteInPlace(inst, Op::CmpEq, {l.value, r.value});
            if (l.type == Type::F64) narrowCompare(b, i);
        } else {
            bool c0 = false;
            bool c1 = false;
            const ValueId i0 = asExactInt32(b, i, l, c0);
            const ValueId i1 = asExactInt32(b, i, r, c1);
            if (i0 != kNoValue && i1 != kNoValue) {
                rewriteInPlace(fn_.blocks[b].instructions[i], Op::CmpEq, {i0, i1});
            } else {
                const ValueId a = asF64(b, i, l);
                const ValueId c = asF64(b, i, r);
                rewriteInPlace(fn_.blocks[b].instructions[i], Op::CmpEq, {a, c});
            }
        }
        changed_ = true;
        return true;
    }
    if (l.type == Type::Bool && r.type == Type::Bool) {
        rewriteInPlace(inst, Op::CmpEq, {l.value, r.value});
        changed_ = true;
        return true;
    }
    // A Boolean is never strictly equal to a Number. (Loosely it may be:
    // `true == 1`, which converts; that is left alone.)
    const bool boolAndNumber = (l.type == Type::Bool && isNumeric(r.type)) ||
                               (r.type == Type::Bool && isNumeric(l.type));
    if (inst.op == Op::StrictEq && boolAndNumber) {
        redundancy::makeBoolConstant(inst, false);
        changed_ = true;
        return true;
    }
    return false;
}

bool BoxFolder::foldRelational(BlockId b, size_t i, const BoxSource& l, const BoxSource& r) {
    if (!isNumeric(l.type) || !isNumeric(r.type)) return false;
    Op op = Op::CmpLt;
    switch (fn_.blocks[b].instructions[i].op) {
        case Op::RelLt: op = Op::CmpLt; break;
        case Op::RelGt: op = Op::CmpGt; break;
        case Op::RelLe: op = Op::CmpLe; break;
        case Op::RelGe: op = Op::CmpGe; break;
        default: return false;
    }
    ValueId a = l.value;
    ValueId c = r.value;
    if (l.type != r.type) {
        bool c0 = false;
        bool c1 = false;
        const ValueId i0 = asExactInt32(b, i, l, c0);
        const ValueId i1 = asExactInt32(b, i, r, c1);
        if (i0 != kNoValue && i1 != kNoValue) {
            rewriteInPlace(fn_.blocks[b].instructions[i], op, {i0, i1});
            changed_ = true;
            return true;
        }
        a = asF64(b, i, l);
        c = asF64(b, i, r);
    }
    rewriteInPlace(fn_.blocks[b].instructions[i], op, {a, c});
    if (l.type == Type::F64 && r.type == Type::F64) narrowCompare(b, i);
    changed_ = true;
    return true;
}

bool BoxFolder::narrowCompare(BlockId b, size_t i) {
    const il::Instruction& inst = fn_.blocks[b].instructions[i];
    if (inst.operands.size() != 2 || defs_.type(inst.operands[0]) != Type::F64 ||
        defs_.type(inst.operands[1]) != Type::F64) {
        return false;
    }
    std::optional<Int32Source> sides[2];
    bool converted = false;
    for (int k = 0; k < 2; ++k) {
        sides[k] = exactInt32(fn_, defs_, inst.operands[k]);
        if (!sides[k]) return false;
        converted = converted || !sides[k]->isConst;
    }
    // Two constants are the fold's.
    if (!converted) return false;
    ValueId xs[2];
    for (int k = 0; k < 2; ++k) {
        if (!sides[k]->isConst) {
            xs[k] = sides[k]->value;
            continue;
        }
        const il::Instruction& at = fn_.blocks[b].instructions[i];
        il::Instruction c = makeConstI32(fn_, sides[k]->constant, at.span, at.inlineScope);
        xs[k] = c.result;
        edits_.insertBefore(b, i, std::move(c));
    }
    il::Instruction& site = fn_.blocks[b].instructions[i];
    rewriteInPlace(site, site.op, {xs[0], xs[1]});
    changed_ = true;
    return true;
}

}  // namespace

bool foldBoxedUses(PhaseContext& ctx) {
    if (ctx.fn.blocks.empty()) return false;
    BoxFolder folder(ctx);
    return folder.run();
}

}  // namespace bronze::opt::repr
