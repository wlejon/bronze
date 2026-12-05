#include "opt/core/edge_facts.h"

#include <algorithm>
#include <cstdint>

namespace bronze::opt {

const char* factKindName(FactKind kind) {
    switch (kind) {
        case FactKind::BoolValue: return "bool";
        case FactKind::I32: return "i32";
        case FactKind::Number: return "number";
        case FactKind::Object: return "object";
        case FactKind::Nullish: return "nullish";
        case FactKind::Hole: return "hole";
        case FactKind::Shape: return "shape";
        case FactKind::ShapeSet: return "shape-set";
        case FactKind::DenseArray: return "dense-array";
        case FactKind::PlainArray: return "plain-array";
        case FactKind::PlainFunction: return "plain-function";
        case FactKind::TypedArray: return "typed-array";
        case FactKind::Array: return "array";
        case FactKind::Callee: return "callee";
        case FactKind::FnConstructs: return "fn-constructs";
        case FactKind::MemberCell: return "member-cell";
        case FactKind::InBounds: return "in-bounds";
        case FactKind::InRange: return "in-range";
        case FactKind::ConstBound: return "const-bound";
        case FactKind::PtrEq: return "ptr-eq";
        case FactKind::String: return "string";
        case FactKind::NoOvf: return "no-ovf";
        case FactKind::NonNeg: return "non-neg";
        case FactKind::Le: return "le";
        case FactKind::HasOwn: return "has-own";
    }
    return "?";
}

namespace {

// How far a chain of `cmp.eq %b, false` negations is followed back. Lowering
// makes one per `!`; four covers anything a program writes on purpose.
constexpr int kMaxNegationDepth = 4;

class Deriver {
public:
    Deriver(const il::Function& fn, const DefUse& defs, BlockId branchBlock, const Cfg* cfg)
        : fn_(fn), defs_(defs), branchBlock_(branchBlock), cfg_(cfg) {}

    void derive(ValueId cond, bool truth, int depth, std::vector<Fact>& out) const {
        out.push_back(Fact{FactKind::BoolValue, true, cond, kNoValue, truth ? 1 : 0, {}});
        const il::Instruction* d = defs_.defInst(fn_, cond);
        // Every test below reads at least one operand; the two-operand ones
        // check for the second themselves.
        if (d == nullptr || d->operands.empty()) return;
        auto valueFact = [&](FactKind kind, int64_t imm = 0) {
            out.push_back(Fact{kind, truth, d->operands[0], kNoValue, imm, {}});
        };
        switch (d->op) {
            case il::Op::IsI32:
                valueFact(FactKind::I32);
                if (const il::Instruction* bx = defs_.defInstIs(fn_, d->operands[0], il::Op::Box);
                    bx != nullptr && bx->boxType == il::Type::F64 && bx->operands.size() == 1) {
                    out.push_back(Fact{FactKind::I32, truth, bx->operands[0], kNoValue, 0, {}});
                }
                return;
            case il::Op::IsNumber: valueFact(FactKind::Number); return;
            case il::Op::IsObject: valueFact(FactKind::Object); return;
            case il::Op::IsNullish: valueFact(FactKind::Nullish); return;
            case il::Op::IsHole: valueFact(FactKind::Hole); return;
            case il::Op::FnCodeIs: valueFact(FactKind::Callee, d->calleeIndex); return;
            case il::Op::FnConstructs:
                memoryFact(cond, FactKind::FnConstructs, truth, d->operands[0], 0, Loc::FnFields, out);
                return;
            case il::Op::IsArray: valueFact(FactKind::Array); return;
            case il::Op::TypeOfIs:
                if (d->immI32 == il::kTypeOfString) valueFact(FactKind::String);
                return;
            case il::Op::InBounds: {
                if (d->operands.size() != 2) return;
                out.push_back(Fact{FactKind::InBounds, truth, d->operands[0], d->operands[1], 0, {}});
                if (!truth) return;
                if (const il::Instruction* k = defs_.defInstIs(fn_, d->operands[0], il::Op::ConstI32);
                    k != nullptr && k->immI32 >= 0 &&
                    static_cast<int64_t>(k->immI32) + d->immI32 <= INT32_MAX) {
                    out.push_back(Fact{FactKind::ConstBound, true, d->operands[1], kNoValue,
                                       static_cast<int64_t>(k->immI32) + d->immI32, {}});
                }
                // A widened test (il_op.h) also bounds its neighbours: with x
                // = base + c0, every base + c for c in c0..c0+span.
                if (d->immI32 <= 0) return;
                const auto [base, c0] =
                    offsetForm(d->operands[0], [&](ValueId v) { return defs_.defInst(fn_, v); });
                if (static_cast<int64_t>(c0) + d->immI32 > INT32_MAX) return;
                out.push_back(Fact{FactKind::InRange, true, base, d->operands[1], packRange(c0, c0 + d->immI32), {}});
                return;
            }
            case il::Op::IsDenseArray: {
                const il::Loc lenLoc = truth ? Loc::ArrayShrink : Loc::ArrayLen;
                const il::LocSet denseLocs = (d->immI32 & il::kDenseNumbers) != 0
                                                 ? (Loc::Shapes | lenLoc | Loc::ElemKinds)
                                                 : (Loc::Shapes | lenLoc);
                memoryFact(cond, FactKind::DenseArray, truth, d->operands[0], d->immI32, denseLocs, out);
                return;
            }
            case il::Op::IsPlainArray:
                memoryFact(cond, FactKind::PlainArray, truth, d->operands[0], 0, Loc::Shapes, out);
                return;
            case il::Op::IsPlainFunction:
                memoryFact(cond, FactKind::PlainFunction, truth, d->operands[0], 0, Loc::Shapes, out);
                return;
            case il::Op::IsTypedArray: {
                // The bare kind test reads nothing that changes, so its fact
                // is about the value; the pristine form also reads the
                // instance shape and the prototype epoch.
                const bool pristine = (d->immI32 & il::kTypedArrayPristineLength) != 0;
                if (pristine) {
                    memoryFact(cond, FactKind::TypedArray, truth, d->operands[0], d->immI32,
                               Loc::Shapes | Loc::Heap, out);
                } else {
                    valueFact(FactKind::TypedArray, d->immI32);
                }
                return;
            }
            case il::Op::PtrEq:
                ptrEq(*d, truth, out);
                return;
            case il::Op::ShapeIn:
                shapeIn(*d, truth, out);
                return;
            case il::Op::ShapeHasOwn: {
                if (d->operands.size() != 1) return;
                const ValueId shapeVal = d->operands[0];
                const int64_t packed = packHasOwn(d->keyIndex, d->immI32);
                const bool write = (d->immI32 & il::kHasOwnWrite) != 0;
                // A shape's own slot layout is immutable; write mode also checks
                // USEDPROTO, which can change when an object becomes a prototype.
                if (write) {
                    memoryFact(cond, FactKind::HasOwn, truth, shapeVal, packed, Loc::Shapes, out);
                } else {
                    out.push_back(Fact{FactKind::HasOwn, truth, shapeVal, kNoValue, packed, {}});
                }
                const il::Instruction* load = defs_.defInst(fn_, shapeVal);
                if (load != nullptr && load->op == il::Op::LoadShape && load->operands.size() == 1) {
                    memoryFact(shapeVal, FactKind::HasOwn, truth, load->operands[0], packed, Loc::Shapes, out);
                }
                return;
            }
            case il::Op::CmpEq:
            case il::Op::CmpNe:
                if (d->operands.size() == 2 &&
                    ((d->op == il::Op::CmpEq && truth) || (d->op == il::Op::CmpNe && !truth))) {
                    for (ValueId op : d->operands) {
                        if (defs_.type(op) == il::Type::F64 && isCharCodeAt(op)) {
                            out.push_back(Fact{FactKind::I32, true, op, kNoValue, 0, {}});
                        }
                    }
                }
                if (depth < kMaxNegationDepth) negation(*d, truth, depth, out);
                return;
            case il::Op::AddWouldOvf:
            case il::Op::SubWouldOvf:
            case il::Op::MulWouldOvf:
                if (d->operands.size() == 2) {
                    const int64_t kind = d->op == il::Op::AddWouldOvf ? 0
                                       : d->op == il::Op::SubWouldOvf ? 1
                                                                      : 2;
                    out.push_back(Fact{FactKind::NoOvf, !truth, d->operands[0], d->operands[1], kind, {}});
                }
                return;
            case il::Op::CmpLt:
            case il::Op::CmpLe:
            case il::Op::CmpGt:
            case il::Op::CmpGe:
                cmpFacts(*d, truth, out);
                return;
            default:
                return;
        }
    }

private:
    using Loc = il::Loc;

    bool isCharCodeAt(ValueId v) const {
        return defs_.defInstIs(fn_, v, il::Op::StringCharCodeAt) != nullptr;
    }

    void cmpFacts(const il::Instruction& d, bool truth, std::vector<Fact>& out) const {
        if (d.operands.size() != 2) return;
        const ValueId l = d.operands[0];
        const ValueId r = d.operands[1];
        if (truth && defs_.type(l) == il::Type::F64 && defs_.type(r) == il::Type::F64) {
            if (isCharCodeAt(l)) out.push_back(Fact{FactKind::I32, true, l, kNoValue, 0, {}});
            if (isCharCodeAt(r)) out.push_back(Fact{FactKind::I32, true, r, kNoValue, 0, {}});
        }
        if (defs_.type(l) != il::Type::I32 || defs_.type(r) != il::Type::I32) return;
        const bool lLeR = (truth && (d.op == il::Op::CmpLe || d.op == il::Op::CmpLt)) ||
                          (!truth && (d.op == il::Op::CmpGt || d.op == il::Op::CmpGe));
        const ValueId a = lLeR ? l : r;
        const ValueId b = lLeR ? r : l;
        out.push_back(Fact{FactKind::Le, true, a, b, 0, {}});
        if (const il::Instruction* kc = defs_.defInstIs(fn_, a, il::Op::ConstI32);
            kc != nullptr && kc->immI32 >= 0) {
            out.push_back(Fact{FactKind::NonNeg, true, b, kNoValue, 0, {}});
        }
        if ((d.op == il::Op::CmpLt && truth) || (d.op == il::Op::CmpGe && !truth)) {
            if (const il::Instruction* kc = defs_.defInstIs(fn_, l, il::Op::ConstI32);
                kc != nullptr && kc->immI32 >= -1) {
                out.push_back(Fact{FactKind::NonNeg, true, r, kNoValue, 0, {}});
            }
        }
        if ((d.op == il::Op::CmpGt && truth) || (d.op == il::Op::CmpLe && !truth)) {
            if (const il::Instruction* kc = defs_.defInstIs(fn_, r, il::Op::ConstI32);
                kc != nullptr && kc->immI32 >= -1) {
                out.push_back(Fact{FactKind::NonNeg, true, l, kNoValue, 0, {}});
            }
        }
    }

    // Whether the instruction defining `tested` sits in the branch's block
    // (or in an earlier block with no write of `deps` along any path to the
    // terminator).
    bool freshAtBranch(ValueId tested, il::LocSet deps) const {
        const DefSite& site = defs_.def(tested);
        if (site.kind != DefSite::Kind::Instruction) return false;
        const auto& brInsts = fn_.blocks[branchBlock_].instructions;
        if (site.block == branchBlock_) {
            for (size_t i = site.index + 1; i + 1 < brInsts.size(); ++i) {
                if (il::effectsOf(brInsts[i]).writes.intersects(deps)) return false;
            }
            return true;
        }
        if (cfg_ == nullptr || cfg_->inEdges(branchBlock_).empty()) return false;
        const auto& defInsts = fn_.blocks[site.block].instructions;
        for (size_t i = site.index + 1; i < defInsts.size(); ++i) {
            if (il::effectsOf(defInsts[i]).writes.intersects(deps)) return false;
        }
        for (size_t i = 0; i + 1 < brInsts.size(); ++i) {
            if (il::effectsOf(brInsts[i]).writes.intersects(deps)) return false;
        }
        BlockId seen[64];
        size_t seenCount = 0;
        std::vector<BlockId> work;
        for (const Edge& e : cfg_->inEdges(branchBlock_)) {
            if (!cfg_->reachable(e.from)) continue;
            if (e.from == site.block) {
                if (e.kind == EdgeKind::Throw) return false;
                continue;
            }
            work.push_back(e.from);
        }
        while (!work.empty()) {
            const BlockId u = work.back();
            work.pop_back();
            bool dup = false;
            for (size_t i = 0; i < seenCount; ++i) {
                if (seen[i] == u) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            if (u == 0 || cfg_->inEdges(u).empty() || seenCount >= 64) return false;
            seen[seenCount++] = u;
            for (const il::Instruction& inst : fn_.blocks[u].instructions) {
                if (il::effectsOf(inst).writes.intersects(deps)) return false;
            }
            for (const Edge& e : cfg_->inEdges(u)) {
                if (!cfg_->reachable(e.from)) continue;
                if (e.from == site.block) {
                    if (e.kind == EdgeKind::Throw) return false;
                    continue;
                }
                work.push_back(e.from);
            }
        }
        return true;
    }

    void memoryFact(ValueId tested, FactKind kind, bool truth, ValueId subject, int64_t imm,
                    il::LocSet deps, std::vector<Fact>& out) const {
        if (!freshAtBranch(tested, deps)) return;
        out.push_back(Fact{kind, truth, subject, kNoValue, imm, deps});
    }

    // `ptr.eq (load.shape %x), (shape.cell n)`, either way round, is the
    // shape test; any other pair is a plain pointer equality.
    void ptrEq(const il::Instruction& d, bool truth, std::vector<Fact>& out) const {
        if (d.operands.size() != 2) return;
        const ValueId a = d.operands[0];
        const ValueId b = d.operands[1];
        for (int flip = 0; flip < 2; ++flip) {
            const ValueId loadId = flip ? b : a;
            const ValueId cellId = flip ? a : b;
            const il::Instruction* load = defs_.defInstIs(fn_, loadId, il::Op::LoadShape);
            const il::Instruction* cell = defs_.defInstIs(fn_, cellId, il::Op::ShapeCell);
            if (load == nullptr || cell == nullptr) continue;
            shapeFacts(loadId, *load, {static_cast<uint32_t>(cell->immI32)}, truth, out);
            return;
        }
        if (truth) {
            for (int flip = 0; flip < 2; ++flip) {
                const ValueId shapeId = flip ? b : a;
                const ValueId cellId = flip ? a : b;
                const il::Instruction* cell = defs_.defInstIs(fn_, cellId, il::Op::MemberCell);
                if (cell != nullptr && freshAtBranch(cellId, Loc::Protos)) {
                    out.push_back(Fact{FactKind::MemberCell, true, shapeId, kNoValue, cell->immI32, Loc::Protos});
                    break;
                }
            }
        }
        out.push_back(Fact{FactKind::PtrEq, truth, a, b, 0, {}});
    }

    // `shape.in (load.shape %x), (shape.cell n1), ...`: the set on the true
    // edge, none of the cells on the false one.
    void shapeIn(const il::Instruction& d, bool truth, std::vector<Fact>& out) const {
        const il::Instruction* load = defs_.defInstIs(fn_, d.operands[0], il::Op::LoadShape);
        if (load == nullptr || load->operands.size() != 1) return;
        std::vector<uint32_t> cells;
        for (size_t i = 1; i < d.operands.size(); ++i) {
            const il::Instruction* cell = defs_.defInstIs(fn_, d.operands[i], il::Op::ShapeCell);
            if (cell == nullptr) return;
            cells.push_back(static_cast<uint32_t>(cell->immI32));
        }
        shapeFacts(d.operands[0], *load, std::move(cells), truth, out);
    }

    // What a test of shape word `word` (a `load.shape` of an object) against
    // `cells` proves: about the word always, since a word never changes; about
    // the object only when the load is fresh at the branch (the shape word
    // was read at the load, so that is the read that has to be fresh, not the
    // compare). One cell is a Shape fact; on the true edge several are one
    // ShapeSet fact; on the false edge each cell is a failed Shape fact.
    void shapeFacts(ValueId word, const il::Instruction& load, std::vector<uint32_t> cells, bool truth,
                    std::vector<Fact>& out) const {
        std::sort(cells.begin(), cells.end());
        cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
        const ValueId object = load.operands[0];
        const bool fresh = freshAtBranch(word, Loc::Shapes);
        auto push = [&](ValueId subject, il::LocSet deps) {
            if (truth && cells.size() > 1) {
                Fact f{FactKind::ShapeSet, true, subject, kNoValue, 0, deps};
                f.cells = cells;
                out.push_back(std::move(f));
                return;
            }
            for (uint32_t c : cells) out.push_back(Fact{FactKind::Shape, truth, subject, kNoValue, c, deps});
        };
        push(word, {});
        if (fresh) push(object, Loc::Shapes);
    }

    // `cmp.eq %o, <const bool k>` (lowering's `!`) and `cmp.ne`, either way
    // round: on this edge %o is known, and whatever %o was tested from is
    // known with it.
    void negation(const il::Instruction& d, bool truth, int depth, std::vector<Fact>& out) const {
        if (d.operands.size() != 2) return;
        for (int flip = 0; flip < 2; ++flip) {
            const ValueId constId = d.operands[flip ? 0 : 1];
            const ValueId other = d.operands[flip ? 1 : 0];
            const il::Instruction* k = defs_.defInstIs(fn_, constId, il::Op::ConstBool);
            if (k == nullptr || defs_.type(other) != il::Type::Bool) continue;
            const bool equal = d.op == il::Op::CmpEq ? truth : !truth;
            const bool kValue = k->immI32 != 0;
            derive(other, equal ? kValue : !kValue, depth + 1, out);
            return;
        }
    }

    const il::Function& fn_;
    const DefUse& defs_;
    BlockId branchBlock_;
    const Cfg* cfg_;
};

}  // namespace

EdgeFacts branchFacts(const il::Function& fn, const DefUse& defs, BlockId b, const Cfg* cfg) {
    EdgeFacts facts;
    const il::Block& block = fn.blocks[b];
    if (block.instructions.empty()) return facts;
    const il::Instruction& term = block.instructions.back();
    if (term.op != il::Op::Branch || term.operands.empty()) return facts;
    // A `br` whose two arms reach the same block proves nothing on either;
    // the verifier refuses it, and this does not rely on that.
    if (term.target.block == term.elseTarget.block) return facts;
    const Deriver deriver(fn, defs, b, cfg);
    deriver.derive(term.operands[0], true, 0, facts.onTrue);
    deriver.derive(term.operands[0], false, 0, facts.onFalse);
    return facts;
}

std::vector<Fact> entryFacts(const il::Function& fn, const Cfg& cfg, const DefUse& defs, BlockId b) {
    const std::optional<Edge> edge = cfg.uniqueInEdge(b);
    if (!edge || (edge->kind != EdgeKind::BranchThen && edge->kind != EdgeKind::BranchElse)) return {};
    EdgeFacts facts = branchFacts(fn, defs, edge->from, &cfg);
    return edge->kind == EdgeKind::BranchThen ? std::move(facts.onTrue) : std::move(facts.onFalse);
}

}  // namespace bronze::opt
