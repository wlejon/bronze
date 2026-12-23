#include "check/prove_typed_array.h"

#include "abi/bronze_abi.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {

constexpr uint64_t kCanonicalNanBits = 0x7FF8000000000000ULL;
constexpr uint32_t kMaxTaCallDepth = 4;

bool parseCanonicalIndexKeyIl(std::string_view key, uint32_t& outIdx) noexcept {
    if (key.empty() || key.size() > 10 || (key.size() > 1 && key[0] == '0')) return false;
    uint64_t v = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        v = v * 10u + static_cast<uint64_t>(c - '0');
    }
    if (v > static_cast<uint64_t>(INT32_MAX)) return false;
    outIdx = static_cast<uint32_t>(v);
    return true;
}

BVNodeId bAnd(BVContext& ctx, BVNodeId a, BVNodeId b) {
    const auto& ns = ctx.nodes();
    if (ns[a].op == BVOp::Const && ns[a].imm == 0) return a;
    if (ns[b].op == BVOp::Const && ns[b].imm == 0) return b;
    if (ns[a].op == BVOp::Const && ns[a].imm == 1) return b;
    if (ns[b].op == BVOp::Const && ns[b].imm == 1) return a;
    return ctx.make_binary(BVOp::And, a, b, 1);
}

BVNodeId bOr(BVContext& ctx, BVNodeId a, BVNodeId b) {
    const auto& ns = ctx.nodes();
    if (ns[a].op == BVOp::Const && ns[a].imm == 1) return a;
    if (ns[b].op == BVOp::Const && ns[b].imm == 1) return b;
    if (ns[a].op == BVOp::Const && ns[a].imm == 0) return b;
    if (ns[b].op == BVOp::Const && ns[b].imm == 0) return a;
    return ctx.make_binary(BVOp::Or, a, b, 1);
}

BVNodeId bNot(BVContext& ctx, BVNodeId a) {
    const auto& ns = ctx.nodes();
    if (ns[a].op == BVOp::Const) return ctx.make_const(ns[a].imm ? 0 : 1, 1);
    return ctx.make_unary(BVOp::Not, a, 1);
}

struct SymIlVal {
    BVNodeId val = 0;     // 64-bit f64 (Number) or 64-bit zext bool (Bool) or 0 (Null/Undef)
    BVNodeId kind = 0;    // kKindWidth-bit tag
    BVNodeId i32Val = 0;  // 32-bit exact int32 when isI32 == true
    bool isI32 = false;
    int taSlot = -1;
};

struct BlockExecState {
    BVNodeId cond = 0;
    std::unordered_map<il::ValueId, SymIlVal> vals;
    std::vector<std::vector<BVNodeId>> taElems;
};

void computeIlRpo(const il::Function& fn,
                  il::BlockId bid,
                  std::unordered_set<il::BlockId>& visited,
                  std::vector<il::BlockId>& postorder) {
    if (bid == il::kNoBlock || bid >= fn.blocks.size() || !visited.insert(bid).second) return;
    const auto& blk = fn.blocks[bid];
    if (!blk.instructions.empty()) {
        const auto& term = blk.instructions.back();
        if (term.op == il::Op::Jump) {
            computeIlRpo(fn, term.target.block, visited, postorder);
        } else if (term.op == il::Op::Branch) {
            computeIlRpo(fn, term.elseTarget.block, visited, postorder);
            computeIlRpo(fn, term.target.block, visited, postorder);
        }
    }
    postorder.push_back(bid);
}

class TypedArrayIlSymExec {
public:
    TypedArrayIlSymExec(BVContext& ctx, const il::Module& mod, const CertifiedIlTvOptions& opts)
        : ctx_(ctx), mod_(mod), opts_(opts) {
        zero1_ = ctx_.make_const(0, 1);
        one1_ = ctx_.make_const(1, 1);
        zero64_ = ctx_.make_const(0, 64);
        nan64_ = ctx_.make_const(kCanonicalNanBits, 64);
        kNum_ = ctx_.make_const(kKindNumber, kKindWidth);
        kBool_ = ctx_.make_const(kKindBool, kKindWidth);
        kUndef_ = ctx_.make_const(kKindNullish, kKindWidth);
        kNull_ = ctx_.make_const(kKindNull, kKindWidth);
    }

    bool evalFunction(const il::Function& fn,
                      const std::vector<SymIlVal>& callerArgs,
                      BVNodeId entryCond,
                      CertifiedTaState& taState,
                      uint32_t depth,
                      SymIlVal& outRet,
                      BVNodeId& outThrew,
                      BVNodeId& outExceed,
                      std::string& reasonOut) {
        if (depth > kMaxTaCallDepth) {
            reasonOut = "helper call depth exceeded in TypedArray IL symbolic execution";
            return false;
        }
        std::unordered_set<il::BlockId> vis;
        std::vector<il::BlockId> rpo;
        computeIlRpo(fn, 0, vis, rpo);
        std::reverse(rpo.begin(), rpo.end());
        std::unordered_map<il::BlockId, size_t> rpoPos;
        for (size_t i = 0; i < rpo.size(); ++i) rpoPos[rpo[i]] = i;

        // Collect Math global tokens and FunctionRef targets in this function.
        std::unordered_set<il::ValueId> mathTokens;
        std::unordered_map<il::ValueId, uint32_t> funcRefTargets;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if (inst.op == il::Op::GlobalGet && inst.result != il::kNoValue &&
                    inst.keyIndex < mod_.keyConstants.size() && mod_.keyConstants[inst.keyIndex] == "Math") {
                    mathTokens.insert(inst.result);
                } else if (inst.op == il::Op::FunctionRef && inst.result != il::kNoValue) {
                    funcRefTargets[inst.result] = inst.calleeIndex;
                }
            }
        }

        const uint32_t maxLevel = std::max(1u, opts_.loopUnrollBound);
        std::vector<std::vector<BlockExecState>> pending(maxLevel + 1, std::vector<BlockExecState>(rpo.size()));
        for (auto& lvl : pending) {
            for (auto& st : lvl) st.cond = zero1_;
        }

        const size_t firstSrc = fn.firstSourceParam();
        BlockExecState initSt;
        initSt.cond = entryCond;
        initSt.taElems = taState.snapshotElems();
        for (size_t i = 0; i < fn.callerParamCount(); ++i) {
            const il::ValueId pid = static_cast<il::ValueId>(firstSrc + i);
            initSt.vals[pid] = (i < callerArgs.size()) ? callerArgs[i] : makeUndef();
        }
        pending[0][0] = std::move(initSt);

        bool anyRet = false;
        SymIlVal accRet = makeUndef();
        std::vector<std::vector<BVNodeId>> accTaElems = taState.snapshotElems();
        outThrew = zero1_;
        outExceed = zero1_;

        auto routeEdge = [&](size_t srcBi, uint32_t srcLevel, BVNodeId edgeCond,
                             const il::BlockTarget& tgt,
                             const std::unordered_map<il::ValueId, SymIlVal>& curVals,
                             const std::vector<std::vector<BVNodeId>>& curElems) -> bool {
            if (edgeCond == zero1_) return true;
            auto posIt = rpoPos.find(tgt.block);
            if (posIt == rpoPos.end()) {
                reasonOut = "branch target block missing from RPO";
                return false;
            }
            const size_t dstBi = posIt->second;
            const uint32_t dstLevel = (dstBi <= srcBi) ? (srcLevel + 1u) : srcLevel;
            if (dstLevel > maxLevel) {
                outExceed = bOr(ctx_, outExceed, edgeCond);
                return true;
            }
            const auto& dstBlk = fn.blocks[tgt.block];
            auto& dstSt = pending[dstLevel][dstBi];

            std::unordered_map<il::ValueId, SymIlVal> nextVals = curVals;
            const size_t nArgs = std::min(tgt.args.size(), dstBlk.params.size());
            for (size_t i = 0; i < nArgs; ++i) {
                auto vit = curVals.find(tgt.args[i]);
                if (vit == curVals.end()) {
                    reasonOut = "undefined branch argument value in TypedArray IL symbolic execution";
                    return false;
                }
                nextVals[dstBlk.params[i].id] = vit->second;
            }

            if (dstSt.cond == zero1_) {
                dstSt.cond = edgeCond;
                dstSt.vals = std::move(nextVals);
                dstSt.taElems = curElems;
            } else {
                dstSt.cond = bOr(ctx_, dstSt.cond, edgeCond);
                for (const auto& [vid, nv] : nextVals) {
                    auto oit = dstSt.vals.find(vid);
                    if (oit == dstSt.vals.end()) {
                        dstSt.vals.emplace(vid, nv);
                    } else {
                        oit->second = mergeVal(edgeCond, nv, oit->second);
                    }
                }
                for (size_t s = 0; s < dstSt.taElems.size(); ++s) {
                    for (size_t j = 0; j < dstSt.taElems[s].size(); ++j) {
                        if (curElems[s][j] != dstSt.taElems[s][j]) {
                            dstSt.taElems[s][j] = ctx_.make_ite(edgeCond, curElems[s][j], dstSt.taElems[s][j]);
                        }
                    }
                }
            }
            return true;
        };

        for (uint32_t lvl = 0; lvl <= maxLevel; ++lvl) {
            for (size_t bi = 0; bi < rpo.size(); ++bi) {
                auto& st = pending[lvl][bi];
                if (st.cond == zero1_) continue;
                BVNodeId curCond = st.cond;
                auto vals = std::move(st.vals);
                taState.restoreElems(st.taElems);
                st.cond = zero1_;

                const auto& blk = fn.blocks[rpo[bi]];
                auto getOp = [&](il::ValueId id, SymIlVal& out) -> bool {
                    auto it = vals.find(id);
                    if (it == vals.end()) {
                        reasonOut = "missing SSA operand in TypedArray IL symbolic execution";
                        return false;
                    }
                    out = it->second;
                    return true;
                };

                for (const auto& inst : blk.instructions) {
                    if (curCond == zero1_) break;
                    if (!execInst(inst, curCond, lvl, bi, vals, mathTokens, funcRefTargets, taState, depth,
                                  anyRet, accRet, accTaElems, outThrew, outExceed, getOp, routeEdge, reasonOut)) {
                        return false;
                    }
                }
            }
        }

        if (!anyRet && outThrew == zero1_ && outExceed == zero1_) {
            reasonOut = "IL function has no reachable return";
            return false;
        }
        outRet = accRet;
        taState.restoreElems(accTaElems);
        return true;
    }

private:
    BVContext& ctx_;
    const il::Module& mod_;
    const CertifiedIlTvOptions& opts_;
    BVNodeId zero1_ = 0, one1_ = 0, zero64_ = 0, nan64_ = 0;
    BVNodeId kNum_ = 0, kBool_ = 0, kUndef_ = 0, kNull_ = 0;

    SymIlVal makeNum(BVNodeId f64) const { return SymIlVal{f64, kNum_, 0, false, -1}; }
    SymIlVal makeI32(BVNodeId v32) const {
        BVNodeId f64 = ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(v32, 32), 64);
        return SymIlVal{f64, kNum_, v32, true, -1};
    }
    SymIlVal makeBool(BVNodeId b1) const { return SymIlVal{ctx_.make_zext(b1, 63), kBool_, 0, false, -1}; }
    SymIlVal makeUndef() const { return SymIlVal{zero64_, kUndef_, 0, false, -1}; }
    SymIlVal makeNull() const { return SymIlVal{zero64_, kNull_, 0, false, -1}; }

    SymIlVal mergeVal(BVNodeId cond, const SymIlVal& a, const SymIlVal& b) const {
        if (a.taSlot >= 0 && a.taSlot == b.taSlot) return a;
        SymIlVal r;
        r.val = (a.val == b.val) ? a.val : ctx_.make_ite(cond, a.val, b.val);
        r.kind = (a.kind == b.kind) ? a.kind : ctx_.make_ite(cond, a.kind, b.kind);
        if (a.isI32 && b.isI32) {
            r.isI32 = true;
            r.i32Val = (a.i32Val == b.i32Val) ? a.i32Val : ctx_.make_ite(cond, a.i32Val, b.i32Val);
        }
        return r;
    }

    BVNodeId toBoolean(const SymIlVal& v) const {
        BVNodeId isNum = ctx_.make_binary(BVOp::Eq, v.kind, kNum_, 1);
        BVNodeId isBool = ctx_.make_binary(BVOp::Eq, v.kind, kBool_, 1);
        BVNodeId numT = bAnd(ctx_, ctx_.make_binary(BVOp::FEq, v.val, v.val, 1),
                             ctx_.make_binary(BVOp::FNe, v.val, zero64_, 1));
        BVNodeId boolT = ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1);
        return bOr(ctx_, bAnd(ctx_, isNum, numT), bAnd(ctx_, isBool, boolT));
    }

    BVNodeId toNumber(const SymIlVal& v) const {
        BVNodeId isNum = ctx_.make_binary(BVOp::Eq, v.kind, kNum_, 1);
        BVNodeId isBool = ctx_.make_binary(BVOp::Eq, v.kind, kBool_, 1);
        BVNodeId isNull = ctx_.make_binary(BVOp::Eq, v.kind, kNull_, 1);
        BVNodeId oneF = makeF64ConstNode(ctx_, 1.0);
        BVNodeId boolNum = ctx_.make_ite(ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1), oneF, zero64_);
        BVNodeId r = ctx_.make_ite(isNull, zero64_, nan64_);
        r = ctx_.make_ite(isBool, boolNum, r);
        return ctx_.make_ite(isNum, v.val, r);
    }

    BVNodeId toInt32(const SymIlVal& v) const {
        if (v.isI32) return v.i32Val;
        return evalFloatToInt32Node(ctx_, toNumber(v));
    }

    BVNodeId strictEq(const SymIlVal& a, const SymIlVal& b) const {
        BVNodeId sameK = ctx_.make_binary(BVOp::Eq, a.kind, b.kind, 1);
        BVNodeId isNum = ctx_.make_binary(BVOp::Eq, a.kind, kNum_, 1);
        BVNodeId isBool = ctx_.make_binary(BVOp::Eq, a.kind, kBool_, 1);
        BVNodeId numEq = ctx_.make_binary(BVOp::FEq, a.val, b.val, 1);
        BVNodeId boolEq = ctx_.make_binary(BVOp::Eq,
            ctx_.make_binary(BVOp::Ne, a.val, zero64_, 1),
            ctx_.make_binary(BVOp::Ne, b.val, zero64_, 1), 1);
        return bAnd(ctx_, sameK, ctx_.make_ite(isNum, numEq, ctx_.make_ite(isBool, boolEq, one1_)));
    }

    BVNodeId looseEq(const SymIlVal& a, const SymIlVal& b) const {
        BVNodeId aNull = bOr(ctx_, ctx_.make_binary(BVOp::Eq, a.kind, kNull_, 1),
                             ctx_.make_binary(BVOp::Eq, a.kind, kUndef_, 1));
        BVNodeId bNull = bOr(ctx_, ctx_.make_binary(BVOp::Eq, b.kind, kNull_, 1),
                             ctx_.make_binary(BVOp::Eq, b.kind, kUndef_, 1));
        BVNodeId bothNull = bAnd(ctx_, aNull, bNull);
        BVNodeId neither = bAnd(ctx_, bNot(ctx_, aNull), bNot(ctx_, bNull));
        return bOr(ctx_, bothNull, bAnd(ctx_, neither, ctx_.make_binary(BVOp::FEq, toNumber(a), toNumber(b), 1)));
    }

    bool evalMath(std::string_view m, const std::vector<SymIlVal>& args, bool wantI32,
                  SymIlVal& out, std::string& reasonOut) {
        if (m == "abs") {
            out = makeNum(args.empty() ? nan64_ : ctx_.make_unary(BVOp::FAbs, toNumber(args[0]), 64));
            return true;
        }
        if (m == "min" || m == "max") {
            if (args.empty()) {
                const double inf = std::numeric_limits<double>::infinity();
                out = makeNum(makeF64ConstNode(ctx_, m == "min" ? inf : -inf));
                return true;
            }
            if (wantI32) {
                BVNodeId acc32 = toInt32(args[0]);
                for (size_t k = 1; k < args.size(); ++k) {
                    BVNodeId rhs32 = toInt32(args[k]);
                    BVNodeId cmp = ctx_.make_binary(m == "min" ? BVOp::Slt : BVOp::Sgt, acc32, rhs32, 1);
                    acc32 = ctx_.make_ite(cmp, acc32, rhs32);
                }
                out = makeI32(acc32);
                return true;
            }
            BVNodeId acc = toNumber(args[0]);
            for (size_t k = 1; k < args.size(); ++k) {
                BVNodeId rhs = toNumber(args[k]);
                BVNodeId anyNan = bOr(ctx_, ctx_.make_binary(BVOp::FNe, acc, acc, 1),
                                      ctx_.make_binary(BVOp::FNe, rhs, rhs, 1));
                BVNodeId ord = ctx_.make_binary(m == "min" ? BVOp::FMin : BVOp::FMax, acc, rhs, 64);
                acc = ctx_.make_ite(anyNan, nan64_, ord);
            }
            out = makeNum(acc);
            return true;
        }
        if (m == "imul") {
            if (args.size() < 2) { out = wantI32 ? makeI32(ctx_.make_const(0, 32)) : makeNum(zero64_); return true; }
            BVNodeId p = ctx_.make_binary(BVOp::Mul, toInt32(args[0]), toInt32(args[1]), 32);
            out = wantI32 ? makeI32(p) : makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(p, 32), 64));
            return true;
        }
        if (m == "clz32") {
            if (args.empty()) { out = makeNum(makeF64ConstNode(ctx_, 32.0)); return true; }
            BVNodeId clz = makeClz32Symbolic(ctx_, ctx_.make_sext(toInt32(args[0]), 32));
            BVNodeId c32 = ctx_.make_extract(clz, 31, 0);
            out = wantI32 ? makeI32(c32) : makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(c32, 32), 64));
            return true;
        }
        if (m == "sign") {
            if (args.empty()) { out = makeNum(nan64_); return true; }
            BVNodeId a = toNumber(args[0]);
            BVNodeId r = ctx_.make_ite(
                ctx_.make_binary(BVOp::FNe, a, a, 1), a,
                ctx_.make_ite(ctx_.make_binary(BVOp::FEq, a, zero64_, 1), a,
                              ctx_.make_ite(ctx_.make_binary(BVOp::FLt, a, zero64_, 1),
                                            makeF64ConstNode(ctx_, -1.0), makeF64ConstNode(ctx_, 1.0))));
            out = makeNum(r);
            return true;
        }
        if (m == "fround") {
            if (args.empty()) { out = makeNum(nan64_); return true; }
            BVNodeId a = toNumber(args[0]);
            out = makeNum(ctx_.make_unary(BVOp::FpExt, ctx_.make_unary(BVOp::FpTrunc, a, 32), 64));
            return true;
        }
        if (m == "trunc") {
            out = makeNum(args.empty() ? nan64_ : evalFloatTruncSymbolic(ctx_, toNumber(args[0])));
            return true;
        }
        if (m == "floor") {
            out = makeNum(args.empty() ? nan64_ : ctx_.make_unary(BVOp::FFloor, toNumber(args[0]), 64));
            return true;
        }
        if (m == "ceil") {
            out = makeNum(args.empty() ? nan64_ : ctx_.make_unary(BVOp::FCeil, toNumber(args[0]), 64));
            return true;
        }
        if (m == "round") {
            out = makeNum(args.empty() ? nan64_ : evalFloatRoundSymbolic(ctx_, toNumber(args[0])));
            return true;
        }
        reasonOut = "unsupported Math method in TypedArray IL symbolic execution";
        return false;
    }

    template <typename GetOp, typename RouteEdge>
    bool execInst(const il::Instruction& inst,
                  BVNodeId& curCond,
                  uint32_t lvl,
                  size_t bi,
                  std::unordered_map<il::ValueId, SymIlVal>& vals,
                  const std::unordered_set<il::ValueId>& mathTokens,
                  const std::unordered_map<il::ValueId, uint32_t>& funcRefTargets,
                  CertifiedTaState& taState,
                  uint32_t depth,
                  bool& anyRet,
                  SymIlVal& accRet,
                  std::vector<std::vector<BVNodeId>>& accTaElems,
                  BVNodeId& outThrew,
                  BVNodeId& outExceed,
                  GetOp& getOp,
                  RouteEdge& routeEdge,
                  std::string& reasonOut) {
        auto setRes = [&](const SymIlVal& v) {
            if (inst.result != il::kNoValue) vals[inst.result] = v;
        };
        switch (inst.op) {
            case il::Op::ConstF64: setRes(makeNum(makeF64ConstNode(ctx_, inst.immF64))); return true;
            case il::Op::ConstI32: setRes(makeI32(ctx_.make_const(static_cast<uint32_t>(inst.immI32), 32))); return true;
            case il::Op::ConstBool: setRes(makeBool(inst.immI32 ? one1_ : zero1_)); return true;
            case il::Op::ConstUndefined: setRes(makeUndef()); return true;
            case il::Op::ConstNull: setRes(makeNull()); return true;
            case il::Op::GlobalGet:
            case il::Op::FunctionRef:
            case il::Op::KeepAlive:
                return true;

            case il::Op::Box:
            case il::Op::Unbox: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                if (a.taSlot >= 0) { setRes(a); return true; }
                if (inst.op == il::Op::Unbox && inst.type == il::Type::Bool) {
                    setRes(makeBool(toBoolean(a)));
                } else if (inst.op == il::Op::Unbox && inst.type == il::Type::I32) {
                    setRes(makeI32(toInt32(a)));
                } else if (inst.op == il::Op::Unbox && inst.type == il::Type::F64) {
                    setRes(makeNum(toNumber(a)));
                } else {
                    setRes(a);
                }
                return true;
            }
            case il::Op::UnboxF64:
            case il::Op::ToNumeric: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                setRes(makeNum(toNumber(a)));
                return true;
            }
            case il::Op::UnboxI32:
            case il::Op::ToInt32: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                setRes(makeI32(toInt32(a)));
                return true;
            }
            case il::Op::I32ToF64: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(toInt32(a), 32), 64)));
                return true;
            }
            case il::Op::NumericStep: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                BVNodeId delta = makeF64ConstNode(ctx_, inst.immI32 >= 0 ? 1.0 : -1.0);
                setRes(makeNum(ctx_.make_binary(BVOp::FAdd, toNumber(a), delta, 64)));
                return true;
            }
            case il::Op::Neg: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                if (inst.type == il::Type::I32) {
                    setRes(makeI32(ctx_.make_unary(BVOp::Neg, toInt32(a), 32)));
                } else {
                    setRes(makeNum(ctx_.make_unary(BVOp::FNeg, toNumber(a), 64)));
                }
                return true;
            }
            case il::Op::Add:
            case il::Op::Sub:
            case il::Op::Mul:
            case il::Op::Div: {
                SymIlVal a, b;
                if (!getOp(inst.operands[0], a) || !getOp(inst.operands[1], b)) return false;
                if (inst.type == il::Type::I32 && inst.op != il::Op::Div) {
                    BVOp bop = (inst.op == il::Op::Add) ? BVOp::Add : (inst.op == il::Op::Sub) ? BVOp::Sub : BVOp::Mul;
                    setRes(makeI32(ctx_.make_binary(bop, toInt32(a), toInt32(b), 32)));
                } else {
                    BVOp fop = (inst.op == il::Op::Add) ? BVOp::FAdd
                             : (inst.op == il::Op::Sub) ? BVOp::FSub
                             : (inst.op == il::Op::Mul) ? BVOp::FMul : BVOp::FDiv;
                    setRes(makeNum(ctx_.make_binary(fop, toNumber(a), toNumber(b), 64)));
                }
                return true;
            }
            case il::Op::BitAnd:
            case il::Op::BitOr:
            case il::Op::BitXor:
            case il::Op::Shl:
            case il::Op::Shr:
            case il::Op::UShr: {
                SymIlVal a, b;
                if (!getOp(inst.operands[0], a) || !getOp(inst.operands[1], b)) return false;
                BVNodeId l = toInt32(a), r = toInt32(b);
                if (inst.op == il::Op::Shl || inst.op == il::Op::Shr || inst.op == il::Op::UShr) {
                    r = ctx_.make_binary(BVOp::And, r, ctx_.make_const(31, 32), 32);
                }
                BVOp bop = (inst.op == il::Op::BitAnd) ? BVOp::And
                         : (inst.op == il::Op::BitOr)  ? BVOp::Or
                         : (inst.op == il::Op::BitXor) ? BVOp::Xor
                         : (inst.op == il::Op::Shl)    ? BVOp::Shl
                         : (inst.op == il::Op::Shr)    ? BVOp::AShr : BVOp::LShr;
                BVNodeId res32 = ctx_.make_binary(bop, l, r, 32);
                if (inst.op == il::Op::UShr) {
                    setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_zext(res32, 32), 64)));
                } else if (inst.type == il::Type::I32) {
                    setRes(makeI32(res32));
                } else {
                    setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(res32, 32), 64)));
                }
                return true;
            }
            case il::Op::BitNot: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                BVNodeId r32 = ctx_.make_unary(BVOp::Not, toInt32(a), 32);
                setRes(inst.type == il::Type::I32 ? makeI32(r32)
                                                  : makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(r32, 32), 64)));
                return true;
            }
            case il::Op::CmpLt:
            case il::Op::CmpGt:
            case il::Op::CmpLe:
            case il::Op::CmpGe:
            case il::Op::CmpEq:
            case il::Op::CmpNe: {
                SymIlVal a, b;
                if (!getOp(inst.operands[0], a) || !getOp(inst.operands[1], b)) return false;
                if (a.isI32 && b.isI32) {
                    BVOp cop = (inst.op == il::Op::CmpLt) ? BVOp::Slt
                             : (inst.op == il::Op::CmpGt) ? BVOp::Sgt
                             : (inst.op == il::Op::CmpLe) ? BVOp::Sle
                             : (inst.op == il::Op::CmpGe) ? BVOp::Sge
                             : (inst.op == il::Op::CmpEq) ? BVOp::Eq : BVOp::Ne;
                    setRes(makeBool(ctx_.make_binary(cop, a.i32Val, b.i32Val, 1)));
                } else if ((inst.op == il::Op::CmpEq || inst.op == il::Op::CmpNe) &&
                           a.kind == kBool_ && b.kind == kBool_) {
                    BVNodeId eq = ctx_.make_binary(BVOp::Eq, toBoolean(a), toBoolean(b), 1);
                    setRes(makeBool(inst.op == il::Op::CmpEq ? eq : bNot(ctx_, eq)));
                } else {
                    BVOp fop = (inst.op == il::Op::CmpLt) ? BVOp::FLt
                             : (inst.op == il::Op::CmpGt) ? BVOp::FGt
                             : (inst.op == il::Op::CmpLe) ? BVOp::FLe
                             : (inst.op == il::Op::CmpGe) ? BVOp::FGe
                             : (inst.op == il::Op::CmpEq) ? BVOp::FEq : BVOp::FNe;
                    setRes(makeBool(ctx_.make_binary(fop, toNumber(a), toNumber(b), 1)));
                }
                return true;
            }
            case il::Op::RelLt:
            case il::Op::RelGt:
            case il::Op::RelLe:
            case il::Op::RelGe: {
                SymIlVal a, b;
                if (!getOp(inst.operands[0], a) || !getOp(inst.operands[1], b)) return false;
                BVOp fop = (inst.op == il::Op::RelLt) ? BVOp::FLt
                         : (inst.op == il::Op::RelGt) ? BVOp::FGt
                         : (inst.op == il::Op::RelLe) ? BVOp::FLe : BVOp::FGe;
                setRes(makeBool(ctx_.make_binary(fop, toNumber(a), toNumber(b), 1)));
                return true;
            }
            case il::Op::NumTruthy: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                setRes(makeBool(toBoolean(a)));
                return true;
            }
            case il::Op::StrictEq: {
                SymIlVal a, b;
                if (!getOp(inst.operands[0], a) || !getOp(inst.operands[1], b)) return false;
                setRes(makeBool(strictEq(a, b)));
                return true;
            }
            case il::Op::LooseEq: {
                SymIlVal a, b;
                if (!getOp(inst.operands[0], a) || !getOp(inst.operands[1], b)) return false;
                setRes(makeBool(looseEq(a, b)));
                return true;
            }
            case il::Op::IsNullish: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                BVNodeId isN = bOr(ctx_, ctx_.make_binary(BVOp::Eq, a.kind, kNull_, 1),
                                   ctx_.make_binary(BVOp::Eq, a.kind, kUndef_, 1));
                setRes(makeBool(isN));
                return true;
            }
            case il::Op::IsNumber: {
                SymIlVal a;
                if (!getOp(inst.operands[0], a)) return false;
                setRes(makeBool(ctx_.make_binary(BVOp::Eq, a.kind, kNum_, 1)));
                return true;
            }
            case il::Op::InBounds: {
                SymIlVal i, len;
                if (!getOp(inst.operands[0], i) || !getOp(inst.operands[1], len)) return false;
                BVNodeId idx32 = toInt32(i);
                BVNodeId len32 = toInt32(len);
                if (inst.immI32 > 0) {
                    BVNodeId ge0 = ctx_.make_binary(BVOp::Sge, idx32, ctx_.make_const(0, 32), 1);
                    BVNodeId span = ctx_.make_binary(BVOp::Add, idx32, ctx_.make_const(static_cast<uint32_t>(inst.immI32), 32), 32);
                    BVNodeId noOvf = ctx_.make_binary(BVOp::Sge, span, idx32, 1);
                    BVNodeId ltLen = ctx_.make_binary(BVOp::Slt, span, len32, 1);
                    setRes(makeBool(bAnd(ctx_, ge0, bAnd(ctx_, noOvf, ltLen))));
                } else {
                    setRes(makeBool(ctx_.make_binary(BVOp::Ult, idx32, len32, 1)));
                }
                return true;
            }
            case il::Op::PropGet: {
                SymIlVal obj;
                if (!getOp(inst.operands[0], obj) || obj.taSlot < 0 ||
                    inst.keyIndex >= mod_.keyConstants.size()) {
                    reasonOut = "prop.get on non-TypedArray";
                    return false;
                }
                const std::string& key = mod_.keyConstants[inst.keyIndex];
                if (key == "length") {
                    const uint32_t len = taState.buffers[obj.taSlot].length;
                    setRes(makeNum(makeF64ConstNode(ctx_, static_cast<double>(len))));
                    return true;
                }
                uint32_t idxNum = 0;
                if (parseCanonicalIndexKeyIl(key, idxNum)) {
                    BVNodeId idxF64 = makeF64ConstNode(ctx_, static_cast<double>(idxNum));
                    BVNodeId f64 = taState.readElementF64(
                        ctx_, static_cast<size_t>(obj.taSlot), idxF64, kNum_, curCond);
                    setRes(makeNum(f64));
                    return true;
                }
                reasonOut = "unsupported prop.get key on TypedArray";
                return false;
            }
            case il::Op::PropSet: {
                SymIlVal obj, v;
                if (!getOp(inst.operands[0], obj) || !getOp(inst.operands[1], v) || obj.taSlot < 0 ||
                    inst.keyIndex >= mod_.keyConstants.size()) {
                    reasonOut = "prop.set on non-TypedArray";
                    return false;
                }
                uint32_t idxNum = 0;
                if (!parseCanonicalIndexKeyIl(mod_.keyConstants[inst.keyIndex], idxNum)) {
                    reasonOut = "unsupported prop.set key on TypedArray";
                    return false;
                }
                BVNodeId idxF64 = makeF64ConstNode(ctx_, static_cast<double>(idxNum));
                taState.writeElementF64(ctx_, static_cast<size_t>(obj.taSlot), idxF64, kNum_, v.val, v.kind, curCond);
                return true;
            }
            case il::Op::IsTypedArray: {
                SymIlVal obj;
                if (!getOp(inst.operands[0], obj) || obj.taSlot < 0) {
                    reasonOut = "is.typed_array on non-TypedArray";
                    return false;
                }
                const int32_t wantKind = inst.immI32 & 0xFF;
                const bool match = (wantKind == il::kTypedArrayAnyKind) ||
                                   (wantKind == taAbiKind(taState.buffers[obj.taSlot].kind));
                setRes(makeBool(match ? one1_ : zero1_));
                return true;
            }
            case il::Op::TypedLength: {
                SymIlVal obj;
                if (!getOp(inst.operands[0], obj) || obj.taSlot < 0) {
                    reasonOut = "typed.length on non-TypedArray";
                    return false;
                }
                setRes(makeI32(ctx_.make_const(taState.buffers[obj.taSlot].length, 32)));
                return true;
            }
            case il::Op::ElemGet: {
                SymIlVal obj, idx;
                if (!getOp(inst.operands[0], obj) || !getOp(inst.operands[1], idx) || obj.taSlot < 0) {
                    reasonOut = "elem.get on non-TypedArray";
                    return false;
                }
                BVNodeId f64 = taState.readElementF64(ctx_, static_cast<size_t>(obj.taSlot), idx.val, idx.kind, curCond);
                setRes(makeNum(f64));
                return true;
            }
            case il::Op::ElemSet: {
                SymIlVal obj, idx, v;
                if (!getOp(inst.operands[0], obj) || !getOp(inst.operands[1], idx) ||
                    !getOp(inst.operands[2], v) || obj.taSlot < 0) {
                    reasonOut = "elem.set on non-TypedArray";
                    return false;
                }
                taState.writeElementF64(ctx_, static_cast<size_t>(obj.taSlot), idx.val, idx.kind, v.val, v.kind, curCond);
                return true;
            }
            case il::Op::TypedLoad: {
                SymIlVal obj, idx;
                if (!getOp(inst.operands[0], obj) || !getOp(inst.operands[1], idx) || obj.taSlot < 0) {
                    reasonOut = "typed.load on non-TypedArray";
                    return false;
                }
                const auto& buf = taState.buffers[obj.taSlot];
                BVNodeId idx32 = toInt32(idx);
                BVNodeId isOob = bNot(ctx_, ctx_.make_binary(BVOp::Ult, idx32, ctx_.make_const(buf.length, 32), 1));
                taState.oob = bOr(ctx_, taState.oob, bAnd(ctx_, curCond, isOob));
                BVNodeId raw = buf.elems[0];
                for (uint32_t j = 1; j < buf.length; ++j) {
                    BVNodeId eqJ = ctx_.make_binary(BVOp::Eq, idx32, ctx_.make_const(j, 32), 1);
                    raw = ctx_.make_ite(eqJ, buf.elems[j], raw);
                }
                if (inst.type == il::Type::I32) {
                    if (buf.kind == CertifiedTypedArrayKind::Uint32 ||
                        buf.kind == CertifiedTypedArrayKind::Float32) {
                        reasonOut = "typed.load with I32 result unsupported for Uint32/Float32";
                        return false;
                    }
                    BVNodeId r32 = (buf.kind == CertifiedTypedArrayKind::Uint8) ? ctx_.make_zext(raw, 24) : raw;
                    setRes(makeI32(r32));
                } else if (buf.kind == CertifiedTypedArrayKind::Float32) {
                    BVNodeId ext = ctx_.make_unary(BVOp::FpExt, raw, 64);
                    BVNodeId isNan = ctx_.make_binary(BVOp::FNe, ext, ext, 1);
                    setRes(makeNum(ctx_.make_ite(isNan, nan64_, ext)));
                } else if (buf.kind == CertifiedTypedArrayKind::Uint32) {
                    setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_zext(raw, 32), 64)));
                } else {
                    BVNodeId r64 = (buf.kind == CertifiedTypedArrayKind::Uint8) ? ctx_.make_zext(raw, 56)
                                                                                : ctx_.make_sext(raw, 32);
                    setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, r64, 64)));
                }
                return true;
            }
            case il::Op::TypedStore: {
                SymIlVal obj, idx, v;
                if (!getOp(inst.operands[0], obj) || !getOp(inst.operands[1], idx) ||
                    !getOp(inst.operands[2], v) || obj.taSlot < 0) {
                    reasonOut = "typed.store on non-TypedArray";
                    return false;
                }
                auto& buf = taState.buffers[obj.taSlot];
                BVNodeId idx32 = toInt32(idx);
                BVNodeId isOob = bNot(ctx_, ctx_.make_binary(BVOp::Ult, idx32, ctx_.make_const(buf.length, 32), 1));
                taState.oob = bOr(ctx_, taState.oob, bAnd(ctx_, curCond, isOob));
                BVNodeId raw = 0;
                if (buf.kind == CertifiedTypedArrayKind::Float32) {
                    raw = ctx_.make_unary(BVOp::FpTrunc, toNumber(v), 32);
                } else if (buf.kind == CertifiedTypedArrayKind::Uint8) {
                    raw = ctx_.make_extract(toInt32(v), 7, 0);
                } else {
                    raw = toInt32(v);
                }
                BVNodeId eff = bAnd(ctx_, curCond, bNot(ctx_, isOob));
                for (uint32_t j = 0; j < buf.length; ++j) {
                    BVNodeId doW = bAnd(ctx_, eff, ctx_.make_binary(BVOp::Eq, idx32, ctx_.make_const(j, 32), 1));
                    const auto& ns = ctx_.nodes();
                    if (ns[doW].op == BVOp::Const && ns[doW].imm == 0) continue;
                    buf.elems[j] = (ns[doW].op == BVOp::Const && ns[doW].imm == 1)
                                       ? raw : ctx_.make_ite(doW, raw, buf.elems[j]);
                }
                return true;
            }
            case il::Op::MathFn: {
                const auto* info = il::intrinsicInfo(inst.immI32);
                if (!info || inst.operands.size() != static_cast<size_t>(info->arity)) {
                    reasonOut = "unknown math.* intrinsic or arity mismatch";
                    return false;
                }
                std::vector<SymIlVal> margs;
                for (il::ValueId id : inst.operands) {
                    SymIlVal v;
                    if (!getOp(id, v)) return false;
                    margs.push_back(v);
                }
                SymIlVal res;
                if (!evalMath(info->name, margs, inst.type == il::Type::I32, res, reasonOut)) return false;
                setRes(res);
                return true;
            }
            case il::Op::MethodCall: {
                if (inst.operands.empty() || !mathTokens.count(inst.operands[0]) ||
                    inst.keyIndex >= mod_.keyConstants.size()) {
                    reasonOut = "unsupported method.call in TypedArray IL symbolic execution";
                    return false;
                }
                std::vector<SymIlVal> margs;
                for (size_t oi = 1; oi < inst.operands.size(); ++oi) {
                    SymIlVal v;
                    if (!getOp(inst.operands[oi], v)) return false;
                    margs.push_back(v);
                }
                SymIlVal res;
                if (!evalMath(mod_.keyConstants[inst.keyIndex], margs, inst.type == il::Type::I32, res, reasonOut)) {
                    return false;
                }
                setRes(res);
                return true;
            }
            case il::Op::Call:
            case il::Op::DynamicCall: {
                uint32_t calleeIdx = UINT32_MAX;
                size_t firstArg = 0;
                if (inst.op == il::Op::Call) {
                    calleeIdx = inst.calleeIndex;
                } else {
                    auto fit = funcRefTargets.find(inst.operands[0]);
                    if (fit == funcRefTargets.end()) {
                        reasonOut = "unsupported call.dynamic target";
                        return false;
                    }
                    calleeIdx = fit->second;
                    firstArg = 2;
                }
                std::vector<SymIlVal> cargs;
                for (size_t oi = firstArg; oi < inst.operands.size(); ++oi) {
                    SymIlVal v;
                    if (!getOp(inst.operands[oi], v)) return false;
                    cargs.push_back(v);
                }
                SymIlVal subRet;
                BVNodeId subThrew = zero1_, subExceed = zero1_;
                if (!evalFunction(mod_.functions[calleeIdx], cargs, curCond, taState, depth + 1,
                                  subRet, subThrew, subExceed, reasonOut)) {
                    return false;
                }
                outThrew = bOr(ctx_, outThrew, bAnd(ctx_, curCond, subThrew));
                outExceed = bOr(ctx_, outExceed, bAnd(ctx_, curCond, subExceed));
                curCond = bAnd(ctx_, curCond, bAnd(ctx_, bNot(ctx_, subThrew), bNot(ctx_, subExceed)));
                setRes(subRet);
                return true;
            }
            case il::Op::Jump:
                return routeEdge(bi, lvl, curCond, inst.target, vals, taState.snapshotElems());
            case il::Op::Branch: {
                SymIlVal cv;
                if (!getOp(inst.operands[0], cv)) return false;
                BVNodeId c1 = toBoolean(cv);
                const auto snap = taState.snapshotElems();
                if (!routeEdge(bi, lvl, bAnd(ctx_, curCond, c1), inst.target, vals, snap)) return false;
                return routeEdge(bi, lvl, bAnd(ctx_, curCond, bNot(ctx_, c1)), inst.elseTarget, vals, snap);
            }
            case il::Op::Throw:
                outThrew = bOr(ctx_, outThrew, curCond);
                curCond = zero1_;
                return true;
            case il::Op::Ret: {
                SymIlVal rv = makeUndef();
                if (!inst.operands.empty() && !getOp(inst.operands[0], rv)) return false;
                const auto curSnap = taState.snapshotElems();
                if (!anyRet) {
                    anyRet = true;
                    accRet = rv;
                    accTaElems = curSnap;
                } else {
                    accRet = mergeVal(curCond, rv, accRet);
                    for (size_t s = 0; s < accTaElems.size(); ++s) {
                        for (size_t j = 0; j < accTaElems[s].size(); ++j) {
                            if (curSnap[s][j] != accTaElems[s][j]) {
                                accTaElems[s][j] = ctx_.make_ite(curCond, curSnap[s][j], accTaElems[s][j]);
                            }
                        }
                    }
                }
                curCond = zero1_;
                return true;
            }
            default:
                reasonOut = std::string("unhandled IL opcode in TypedArray symbolic execution: ") +
                            il::opName(inst.op);
                return false;
        }
    }
};

}  // namespace

bool runTypedArrayIlSymbolic(BVContext& ctx,
                             const il::Module& mod,
                             const il::Function& fn,
                             const std::vector<BVNodeId>& argNodes,
                             const CertifiedTaState& initialTaState,
                             const CertifiedIlTvOptions& opts,
                             BVNodeId& outRet,
                             BVNodeId& outKind,
                             BVNodeId& outThrew,
                             BVNodeId& outExceed,
                             CertifiedTaState& outTaState,
                             std::string& reasonOut) {
    outTaState = initialTaState;
    std::vector<SymIlVal> symArgs;
    symArgs.reserve(argNodes.size());
    const BVNodeId kNum = ctx.make_const(kKindNumber, kKindWidth);
    const BVNodeId zero64 = ctx.make_const(0, 64);
    for (size_t i = 0; i < argNodes.size(); ++i) {
        size_t slotIdx = 0;
        if (outTaState.findByParam(static_cast<uint32_t>(i), &slotIdx)) {
            symArgs.push_back(SymIlVal{zero64, kNum, 0, false, static_cast<int>(slotIdx)});
        } else {
            symArgs.push_back(SymIlVal{argNodes[i], kNum, 0, false, -1});
        }
    }
    TypedArrayIlSymExec exec(ctx, mod, opts);
    SymIlVal retVal;
    if (!exec.evalFunction(fn, symArgs, ctx.make_const(1, 1), outTaState, 0,
                           retVal, outThrew, outExceed, reasonOut)) {
        return false;
    }
    outRet = retVal.val;
    outKind = retVal.kind;
    return true;
}

}  // namespace bronze::check
