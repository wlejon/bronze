#include "check/prove_il_mir_rich_internal.h"

#include "abi/bronze_abi.h"
#include "check/prove_equiv_heap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bronze::check::rich_detail {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {

constexpr uint64_t kCanonicalNanBits = 0x7FF8000000000000ULL;
constexpr uint32_t kMaxRichCallDepth = 4;
constexpr uint32_t kMaxEnvDepth = 8;
constexpr uint32_t kMaxEnvIndex = 63;

}  // namespace

bool validateRichOptions(const CertifiedIlTvOptions& opts, size_t nSrcParams, std::string& errOut) {
    if (!opts.floatMode) {
        errOut = "rich certified IL/MIR TV requires floatMode = true";
        return false;
    }
    if (!opts.typedArrayParams.empty()) {
        errOut = "combining typedArrayParams with rich dynamic/env/exception TV is not yet supported";
        return false;
    }
    if (opts.domainMin > opts.domainMax) {
        errOut = "invalid input domain: domainMin > domainMax";
        return false;
    }
    std::unordered_set<uint32_t> seenParams;
    for (const auto& dp : opts.dynamicParams) {
        if (dp.paramIndex >= nSrcParams) {
            errOut = "dynamic param index out of range";
            return false;
        }
        if (!seenParams.insert(dp.paramIndex).second) {
            errOut = "duplicate dynamic param contract";
            return false;
        }
        if (!dp.allowNumber && !dp.allowBool && !dp.allowUndefined && !dp.allowNull) {
            errOut = "dynamic param contract must allow at least one primitive kind";
            return false;
        }
    }
    std::set<SlotKey> seenSlots;
    for (const auto& sl : opts.envSlots) {
        if (sl.depth > kMaxEnvDepth || sl.index > kMaxEnvIndex) {
            errOut = "env slot depth/index out of supported range";
            return false;
        }
        if (!seenSlots.insert({sl.depth, sl.index}).second) {
            errOut = "duplicate env slot contract";
            return false;
        }
    }
    return true;
}

bool isRichAllowedOp(il::Op op) noexcept {
    switch (op) {
        case il::Op::ConstF64: case il::Op::ConstI32: case il::Op::ConstBool:
        case il::Op::ConstUndefined: case il::Op::ConstNull:
        case il::Op::Add: case il::Op::Sub: case il::Op::Neg: case il::Op::Mul: case il::Op::Div:
        case il::Op::ToNumeric: case il::Op::NumericStep: case il::Op::ToInt32:
        case il::Op::BitAnd: case il::Op::BitOr: case il::Op::BitXor:
        case il::Op::Shl: case il::Op::Shr: case il::Op::UShr: case il::Op::BitNot:
        case il::Op::CmpLt: case il::Op::CmpGt: case il::Op::CmpLe: case il::Op::CmpGe:
        case il::Op::CmpEq: case il::Op::CmpNe:
        case il::Op::NumTruthy: case il::Op::StrictEq: case il::Op::LooseEq:
        case il::Op::RelLt: case il::Op::RelGt: case il::Op::RelLe: case il::Op::RelGe:
        case il::Op::IsNullish: case il::Op::IsNumber: case il::Op::TypeOfIs:
        case il::Op::Box: case il::Op::Unbox: case il::Op::UnboxF64: case il::Op::UnboxI32:
        case il::Op::I32ToF64:
        case il::Op::Ret: case il::Op::Jump: case il::Op::Branch: case il::Op::KeepAlive:
            return true;
        default:
            return false;
    }
}

bool checkRichIlFnImpl(const il::Module& mod, const il::Function& fn,
                       const std::set<SlotKey>& declaredSlots,
                       const CertifiedIlTvOptions& opts,
                       uint32_t envBaseDepth,
                       std::unordered_set<uint32_t>& visiting,
                       uint32_t depth,
                       std::string& reasonOut) {
    if (fn.isExternal || fn.isEntryPoint || fn.blocks.empty()) {
        reasonOut = "IL function is external, entry-point, or empty";
        return false;
    }
    if (fn.hasRestParam || fn.needsArguments) {
        reasonOut = "rest/arguments unsupported in rich certified TV";
        return false;
    }
    if (fn.isCoroutineBody()) {
        reasonOut = "coroutine bodies unsupported in rich certified TV";
        return false;
    }
    if (fn.needsThis) {
        reasonOut = "implicit `this` unsupported in rich certified TV";
        return false;
    }
    if (fn.needsEnv && opts.envSlots.empty()) {
        reasonOut = "function requires __env without declared envSlots";
        return false;
    }
    const size_t firstSrc = fn.firstSourceParam();
    const bool hasEnv = fn.needsEnv && firstSrc == 1;
    if (fn.needsEnv && !hasEnv) {
        reasonOut = "unexpected implicit parameter layout for needsEnv function";
        return false;
    }
    for (const auto& blk : fn.blocks) {
        if (blk.handler != il::kNoBlock && !opts.allowExceptions) {
            reasonOut = "exception handler block requires allowExceptions = true";
            return false;
        }
        for (const auto& ins : blk.instructions) {
            auto checkNoBadImplicit = [&](const std::vector<il::ValueId>& ids, bool allowEnvOp0) {
                for (size_t i = 0; i < ids.size(); ++i) {
                    if (ids[i] < firstSrc) {
                        if (allowEnvOp0 && hasEnv && i == 0 && ids[i] == 0) continue;
                        return false;
                    }
                }
                return true;
            };
            if (ins.op == il::Op::EnvGet || ins.op == il::Op::EnvGetTdz ||
                ins.op == il::Op::EnvSet || ins.op == il::Op::EnvInitTdz) {
                const size_t minOps = (ins.op == il::Op::EnvSet) ? 2u : 1u;
                if (opts.envSlots.empty() || !hasEnv || ins.operands.size() < minOps || ins.operands[0] != 0 ||
                    !checkNoBadImplicit(ins.operands, true)) {
                    reasonOut = "env op must access declared __env parameter 0 with valid operand count";
                    return false;
                }
                if (declaredSlots.count({envBaseDepth + ins.envDepth, ins.envIndex}) == 0) {
                    reasonOut = "env slot (" + std::to_string(envBaseDepth + ins.envDepth) + "," +
                                std::to_string(ins.envIndex) + ") not declared in envSlots";
                    return false;
                }
                continue;
            }
            if (ins.op == il::Op::Throw || ins.op == il::Op::ExcTake) {
                if (!opts.allowExceptions) {
                    reasonOut = "throw/exc.take requires allowExceptions = true";
                    return false;
                }
                if (!checkNoBadImplicit(ins.operands, false)) {
                    reasonOut = "implicit parameter passed to throw/exc.take";
                    return false;
                }
                continue;
            }
            if (ins.op == il::Op::Call) {
                if (depth >= kMaxRichCallDepth || ins.calleeIndex >= mod.functions.size()) {
                    reasonOut = "helper call depth or callee index invalid in rich certified TV";
                    return false;
                }
                const il::Function& callee = mod.functions[ins.calleeIndex];
                uint32_t calleeBase = envBaseDepth;
                const bool passEnv = callee.needsEnv && !ins.operands.empty() && ins.operands[0] == 0 && hasEnv;
                if (callee.needsEnv && !passEnv) {
                    reasonOut = "helper call passes unsupported __env argument";
                    return false;
                }
                if (passEnv) {
                    if (ins.callEnvHops != il::Instruction::kNoEnvHops) {
                        calleeBase += ins.callEnvHops;
                    }
                }
                if (!checkNoBadImplicit(ins.operands, passEnv)) {
                    reasonOut = "implicit parameter passed to helper call";
                    return false;
                }
                if (!visiting.insert(ins.calleeIndex).second) {
                    reasonOut = "recursive helper call unsupported in rich certified TV";
                    return false;
                }
                const bool ok = checkRichIlFnImpl(mod, callee, declaredSlots, opts, calleeBase, visiting, depth + 1, reasonOut);
                visiting.erase(ins.calleeIndex);
                if (!ok) return false;
                continue;
            }
            if (!isRichAllowedOp(ins.op) ||
                !checkNoBadImplicit(ins.operands, false) ||
                !checkNoBadImplicit(ins.target.args, false) ||
                !checkNoBadImplicit(ins.elseTarget.args, false)) {
                reasonOut = std::string("unsupported IL op or implicit ref in rich certified TV: ") +
                            il::opName(ins.op);
                return false;
            }
            if (ins.op == il::Op::Box) {
                const bool scalarBox = (ins.boxType == il::Type::F64 || ins.boxType == il::Type::I32 ||
                                        ins.boxType == il::Type::Bool || ins.boxType == il::Type::Dynamic);
                if (ins.operands.size() != 1u || !scalarBox) {
                    reasonOut = "non-scalar or zero-operand box unsupported in rich certified TV";
                    return false;
                }
            }
            auto expectedMinOps = [](il::Op op) noexcept -> size_t {
                switch (op) {
                    case il::Op::Box: case il::Op::Unbox: case il::Op::UnboxF64:
                    case il::Op::UnboxI32: case il::Op::ToNumeric: case il::Op::ToInt32:
                    case il::Op::I32ToF64: case il::Op::NumericStep: case il::Op::Neg:
                    case il::Op::BitNot: case il::Op::NumTruthy: case il::Op::IsNullish:
                    case il::Op::IsNumber: case il::Op::TypeOfIs: case il::Op::Branch:
                        return 1u;
                    case il::Op::Add: case il::Op::Sub: case il::Op::Mul: case il::Op::Div:
                    case il::Op::BitAnd: case il::Op::BitOr: case il::Op::BitXor:
                    case il::Op::Shl: case il::Op::Shr: case il::Op::UShr:
                    case il::Op::CmpLt: case il::Op::CmpGt: case il::Op::CmpLe:
                    case il::Op::CmpGe: case il::Op::CmpEq: case il::Op::CmpNe:
                    case il::Op::RelLt: case il::Op::RelGt: case il::Op::RelLe:
                    case il::Op::RelGe: case il::Op::StrictEq: case il::Op::LooseEq:
                        return 2u;
                    default:
                        return 0u;
                }
            };
            if (ins.operands.size() < expectedMinOps(ins.op)) {
                reasonOut = std::string("missing operand for IL op in rich certified TV: ") + il::opName(ins.op);
                return false;
            }
        }
    }
    return true;
}

bool checkRichIlFunction(const il::Module& mod, const il::Function& fn,
                         const CertifiedIlTvOptions& opts, std::string& reasonOut) {
    std::set<SlotKey> declared;
    for (const auto& sl : opts.envSlots) declared.insert({sl.depth, sl.index});
    std::unordered_set<uint32_t> visiting;
    for (uint32_t fi = 0; fi < mod.functions.size(); ++fi) {
        if (&mod.functions[fi] == &fn) { visiting.insert(fi); break; }
    }
    return checkRichIlFnImpl(mod, fn, declared, opts, 0, visiting, 0, reasonOut);
}

struct RichBlockState {
    BVNodeId cond = 0;
    std::unordered_map<il::ValueId, RichVal> vals;
    std::vector<RichSlotState> env;
    RichVal caughtExc;
};

void computeIlRpo(const il::Function& fn, il::BlockId bid,
                  std::unordered_set<il::BlockId>& visited,
                  std::vector<il::BlockId>& postorder) {
    if (bid == il::kNoBlock || bid >= fn.blocks.size() || !visited.insert(bid).second) return;
    const auto& blk = fn.blocks[bid];
    if (blk.handler != il::kNoBlock) computeIlRpo(fn, blk.handler, visited, postorder);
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

class RichIlSymExec {
public:
    RichIlSymExec(BVContext& ctx, const il::Module& mod, const CertifiedIlTvOptions& opts)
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
                      const std::vector<RichVal>& callerArgs,
                      BVNodeId entryCond,
                      const RichEnvState& envLayout,
                      const std::vector<RichSlotState>& initEnv,
                      uint32_t envBaseDepth,
                      uint32_t depth,
                      RichIlOutcome& out,
                      std::string& reasonOut) {
        if (depth > kMaxRichCallDepth) {
            reasonOut = "helper call depth exceeded in rich IL symbolic execution";
            return false;
        }
        std::unordered_set<il::BlockId> vis;
        std::vector<il::BlockId> rpo;
        computeIlRpo(fn, 0, vis, rpo);
        std::reverse(rpo.begin(), rpo.end());
        std::unordered_map<il::BlockId, size_t> rpoPos;
        for (size_t i = 0; i < rpo.size(); ++i) rpoPos[rpo[i]] = i;

        const uint32_t maxLevel = std::max(1u, opts_.loopUnrollBound);
        std::vector<std::vector<RichBlockState>> pending(maxLevel + 1, std::vector<RichBlockState>(rpo.size()));
        for (auto& lvl : pending) {
            for (auto& st : lvl) {
                st.cond = zero1_;
                st.caughtExc = makeUndef();
            }
        }

        const size_t firstSrc = fn.firstSourceParam();
        pending[0][0].cond = entryCond;
        pending[0][0].env = initEnv;
        for (size_t i = 0; i < fn.callerParamCount(); ++i) {
            const il::ValueId pid = static_cast<il::ValueId>(firstSrc + i);
            pending[0][0].vals[pid] = (i < callerArgs.size()) ? callerArgs[i] : makeUndef();
        }

        bool anyRet = false;
        bool anyThrow = false;
        RichVal accRet = makeUndef();
        RichVal accThrown = makeUndef();
        std::vector<RichSlotState> accNormalEnv = initEnv;
        std::vector<RichSlotState> accThrowEnv = initEnv;
        BVNodeId accThrew = zero1_;
        BVNodeId accExceed = zero1_;

        auto mergeEnv = [&](std::vector<RichSlotState>& dst, BVNodeId cond, const std::vector<RichSlotState>& src) {
            for (size_t i = 0; i < dst.size(); ++i) {
                if (src[i].val != dst[i].val) dst[i].val = ctx_.make_ite(cond, src[i].val, dst[i].val);
                if (src[i].kind != dst[i].kind) dst[i].kind = ctx_.make_ite(cond, src[i].kind, dst[i].kind);
                if (src[i].isTdz != dst[i].isTdz) dst[i].isTdz = ctx_.make_ite(cond, src[i].isTdz, dst[i].isTdz);
            }
        };

        auto routeEdge = [&](size_t srcBi, uint32_t srcLevel, BVNodeId edgeCond,
                             const il::BlockTarget& tgt,
                             const std::unordered_map<il::ValueId, RichVal>& curVals,
                             const std::vector<RichSlotState>& curEnv,
                             const RichVal* thrownPtr) -> bool {
            if (edgeCond == zero1_) return true;
            auto posIt = rpoPos.find(tgt.block);
            if (posIt == rpoPos.end()) {
                reasonOut = "branch/handler target block missing from RPO";
                return false;
            }
            const size_t dstBi = posIt->second;
            const uint32_t dstLevel = (dstBi <= srcBi) ? (srcLevel + 1u) : srcLevel;
            if (dstLevel > maxLevel) {
                accExceed = bOr(ctx_, accExceed, edgeCond);
                return true;
            }
            const auto& dstBlk = fn.blocks[tgt.block];
            auto& dstSt = pending[dstLevel][dstBi];
            std::unordered_map<il::ValueId, RichVal> nextVals = curVals;
            if (!thrownPtr && tgt.args.size() != dstBlk.params.size()) {
                reasonOut = "branch argument count mismatch in rich IL symbolic execution";
                return false;
            }
            const size_t nArgs = std::min(tgt.args.size(), dstBlk.params.size());
            for (size_t i = 0; i < nArgs; ++i) {
                auto vit = curVals.find(tgt.args[i]);
                if (vit == curVals.end()) {
                    reasonOut = "undefined branch argument value in rich IL symbolic execution";
                    return false;
                }
                nextVals[dstBlk.params[i].id] = vit->second;
            }
            if (dstSt.cond == zero1_) {
                dstSt.cond = edgeCond;
                dstSt.vals = std::move(nextVals);
                dstSt.env = curEnv;
                if (thrownPtr) dstSt.caughtExc = *thrownPtr;
            } else {
                dstSt.cond = bOr(ctx_, dstSt.cond, edgeCond);
                for (const auto& [vid, nv] : nextVals) {
                    auto oit = dstSt.vals.find(vid);
                    if (oit == dstSt.vals.end()) dstSt.vals.emplace(vid, nv);
                    else oit->second = mergeVal(edgeCond, nv, oit->second);
                }
                mergeEnv(dstSt.env, edgeCond, curEnv);
                if (thrownPtr) dstSt.caughtExc = mergeVal(edgeCond, *thrownPtr, dstSt.caughtExc);
            }
            return true;
        };

        auto routeThrow = [&](size_t srcBi, uint32_t srcLevel, il::BlockId handler,
                              BVNodeId throwCond, const RichVal& thrownVal,
                              const std::unordered_map<il::ValueId, RichVal>& curVals,
                              const std::vector<RichSlotState>& curEnv) -> bool {
            if (throwCond == zero1_) return true;
            if (handler != il::kNoBlock) {
                il::BlockTarget ht;
                ht.block = handler;
                return routeEdge(srcBi, srcLevel, throwCond, ht, curVals, curEnv, &thrownVal);
            }
            if (!anyThrow) {
                anyThrow = true;
                accThrown = thrownVal;
                accThrowEnv = curEnv;
            } else {
                accThrown = mergeVal(throwCond, thrownVal, accThrown);
                mergeEnv(accThrowEnv, throwCond, curEnv);
            }
            accThrew = bOr(ctx_, accThrew, throwCond);
            return true;
        };

        for (uint32_t lvl = 0; lvl <= maxLevel; ++lvl) {
            for (size_t bi = 0; bi < rpo.size(); ++bi) {
                auto& st = pending[lvl][bi];
                if (st.cond == zero1_) continue;
                BVNodeId curCond = st.cond;
                auto vals = std::move(st.vals);
                auto curEnv = std::move(st.env);
                RichVal caughtExc = st.caughtExc;
                st.cond = zero1_;

                const auto& blk = fn.blocks[rpo[bi]];
                auto getOp = [&](il::ValueId id, RichVal& res) -> bool {
                    auto it = vals.find(id);
                    if (it == vals.end()) {
                        reasonOut = "missing SSA operand in rich IL symbolic execution";
                        return false;
                    }
                    res = it->second;
                    return true;
                };
                auto rejectTdzUse = [&](const RichVal& v) -> bool {
                    const auto& ns = ctx_.nodes();
                    if (!(ns[v.isTdzErr].op == BVOp::Const && ns[v.isTdzErr].imm == 0)) {
                        reasonOut = "inspecting caught TDZ ReferenceError value is unsupported";
                        return false;
                    }
                    return true;
                };

                for (const auto& inst : blk.instructions) {
                    if (curCond == zero1_) break;
                    auto getOpAt = [&](size_t idx, RichVal& res) -> bool {
                        if (idx >= inst.operands.size()) {
                            reasonOut = std::string("missing operand ") + std::to_string(idx) +
                                        " for IL op " + il::opName(inst.op) + " in rich IL symbolic execution";
                            return false;
                        }
                        return getOp(inst.operands[idx], res);
                    };
                    auto setRes = [&](const RichVal& v) {
                        if (inst.result != il::kNoValue) vals[inst.result] = v;
                    };
                    switch (inst.op) {
                        case il::Op::ConstF64: setRes(makeNum(makeF64ConstNode(ctx_, inst.immF64))); break;
                        case il::Op::ConstI32: setRes(makeI32(ctx_.make_const(static_cast<uint32_t>(inst.immI32), 32))); break;
                        case il::Op::ConstBool: setRes(makeBool(inst.immI32 ? one1_ : zero1_)); break;
                        case il::Op::ConstUndefined: setRes(makeUndef()); break;
                        case il::Op::ConstNull: setRes(makeNull()); break;
                        case il::Op::KeepAlive: break;
                        case il::Op::ExcTake: setRes(caughtExc); break;
                        case il::Op::Box:
                        case il::Op::Unbox: {
                            RichVal a;
                            if (!getOpAt(0, a)) return false;
                            if (inst.op == il::Op::Unbox && inst.type != il::Type::Dynamic) {
                                if (!rejectTdzUse(a)) return false;
                            }
                            if (inst.op == il::Op::Unbox && inst.type == il::Type::Bool) setRes(makeBool(toBoolean(a)));
                            else if (inst.op == il::Op::Unbox && inst.type == il::Type::I32) setRes(makeI32(toInt32(a)));
                            else if (inst.op == il::Op::Unbox && inst.type == il::Type::F64) setRes(makeNum(toNumber(a)));
                            else setRes(a);
                            break;
                        }
                        case il::Op::UnboxF64:
                        case il::Op::ToNumeric: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            setRes(makeNum(toNumber(a)));
                            break;
                        }
                        case il::Op::UnboxI32:
                        case il::Op::ToInt32: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            setRes(makeI32(toInt32(a)));
                            break;
                        }
                        case il::Op::I32ToF64: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(toInt32(a), 32), 64)));
                            break;
                        }
                        case il::Op::NumericStep: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            BVNodeId delta = makeF64ConstNode(ctx_, inst.immI32 >= 0 ? 1.0 : -1.0);
                            setRes(makeNum(ctx_.make_binary(BVOp::FAdd, toNumber(a), delta, 64)));
                            break;
                        }
                        case il::Op::Neg: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            if (inst.type == il::Type::I32) setRes(makeI32(ctx_.make_unary(BVOp::Neg, toInt32(a), 32)));
                            else setRes(makeNum(ctx_.make_unary(BVOp::FNeg, toNumber(a), 64)));
                            break;
                        }
                        case il::Op::Add: case il::Op::Sub: case il::Op::Mul: case il::Op::Div: {
                            RichVal a, b;
                            if (!getOpAt(0, a) || !getOpAt(1, b) ||
                                !rejectTdzUse(a) || !rejectTdzUse(b)) return false;
                            if (inst.type == il::Type::I32 && inst.op != il::Op::Div) {
                                BVOp bop = (inst.op == il::Op::Add) ? BVOp::Add : (inst.op == il::Op::Sub) ? BVOp::Sub : BVOp::Mul;
                                setRes(makeI32(ctx_.make_binary(bop, toInt32(a), toInt32(b), 32)));
                            } else {
                                BVOp fop = (inst.op == il::Op::Add) ? BVOp::FAdd : (inst.op == il::Op::Sub) ? BVOp::FSub
                                         : (inst.op == il::Op::Mul) ? BVOp::FMul : BVOp::FDiv;
                                setRes(makeNum(ctx_.make_binary(fop, toNumber(a), toNumber(b), 64)));
                            }
                            break;
                        }
                        case il::Op::BitAnd: case il::Op::BitOr: case il::Op::BitXor:
                        case il::Op::Shl: case il::Op::Shr: case il::Op::UShr: {
                            RichVal a, b;
                            if (!getOpAt(0, a) || !getOpAt(1, b) ||
                                !rejectTdzUse(a) || !rejectTdzUse(b)) return false;
                            BVNodeId l = toInt32(a), r = toInt32(b);
                            if (inst.op == il::Op::Shl || inst.op == il::Op::Shr || inst.op == il::Op::UShr) {
                                r = ctx_.make_binary(BVOp::And, r, ctx_.make_const(31, 32), 32);
                            }
                            BVOp bop = (inst.op == il::Op::BitAnd) ? BVOp::And : (inst.op == il::Op::BitOr) ? BVOp::Or
                                     : (inst.op == il::Op::BitXor) ? BVOp::Xor : (inst.op == il::Op::Shl) ? BVOp::Shl
                                     : (inst.op == il::Op::Shr) ? BVOp::AShr : BVOp::LShr;
                            BVNodeId res32 = ctx_.make_binary(bop, l, r, 32);
                            if (inst.op == il::Op::UShr) setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_zext(res32, 32), 64)));
                            else if (inst.type == il::Type::I32) setRes(makeI32(res32));
                            else setRes(makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(res32, 32), 64)));
                            break;
                        }
                        case il::Op::BitNot: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            BVNodeId r32 = ctx_.make_unary(BVOp::Not, toInt32(a), 32);
                            setRes(inst.type == il::Type::I32 ? makeI32(r32)
                                                              : makeNum(ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(r32, 32), 64)));
                            break;
                        }
                        case il::Op::CmpLt: case il::Op::CmpGt: case il::Op::CmpLe:
                        case il::Op::CmpGe: case il::Op::CmpEq: case il::Op::CmpNe: {
                            RichVal a, b;
                            if (!getOpAt(0, a) || !getOpAt(1, b) ||
                                !rejectTdzUse(a) || !rejectTdzUse(b)) return false;
                            if (a.isI32 && b.isI32) {
                                BVOp cop = (inst.op == il::Op::CmpLt) ? BVOp::Slt : (inst.op == il::Op::CmpGt) ? BVOp::Sgt
                                         : (inst.op == il::Op::CmpLe) ? BVOp::Sle : (inst.op == il::Op::CmpGe) ? BVOp::Sge
                                         : (inst.op == il::Op::CmpEq) ? BVOp::Eq : BVOp::Ne;
                                setRes(makeBool(ctx_.make_binary(cop, a.i32Val, b.i32Val, 1)));
                            } else if ((inst.op == il::Op::CmpEq || inst.op == il::Op::CmpNe) &&
                                       a.kind == kBool_ && b.kind == kBool_) {
                                BVNodeId eq = ctx_.make_binary(BVOp::Eq, toBoolean(a), toBoolean(b), 1);
                                setRes(makeBool(inst.op == il::Op::CmpEq ? eq : bNot(ctx_, eq)));
                            } else {
                                BVOp fop = (inst.op == il::Op::CmpLt) ? BVOp::FLt : (inst.op == il::Op::CmpGt) ? BVOp::FGt
                                         : (inst.op == il::Op::CmpLe) ? BVOp::FLe : (inst.op == il::Op::CmpGe) ? BVOp::FGe
                                         : (inst.op == il::Op::CmpEq) ? BVOp::FEq : BVOp::FNe;
                                setRes(makeBool(ctx_.make_binary(fop, toNumber(a), toNumber(b), 1)));
                            }
                            break;
                        }
                        case il::Op::RelLt: case il::Op::RelGt: case il::Op::RelLe: case il::Op::RelGe: {
                            RichVal a, b;
                            if (!getOpAt(0, a) || !getOpAt(1, b) ||
                                !rejectTdzUse(a) || !rejectTdzUse(b)) return false;
                            BVOp fop = (inst.op == il::Op::RelLt) ? BVOp::FLt : (inst.op == il::Op::RelGt) ? BVOp::FGt
                                     : (inst.op == il::Op::RelLe) ? BVOp::FLe : BVOp::FGe;
                            setRes(makeBool(ctx_.make_binary(fop, toNumber(a), toNumber(b), 1)));
                            break;
                        }
                        case il::Op::NumTruthy: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            setRes(makeBool(toBoolean(a)));
                            break;
                        }
                        case il::Op::StrictEq: {
                            RichVal a, b;
                            if (!getOpAt(0, a) || !getOpAt(1, b) ||
                                !rejectTdzUse(a) || !rejectTdzUse(b)) return false;
                            setRes(makeBool(strictEq(a, b)));
                            break;
                        }
                        case il::Op::LooseEq: {
                            RichVal a, b;
                            if (!getOpAt(0, a) || !getOpAt(1, b) ||
                                !rejectTdzUse(a) || !rejectTdzUse(b)) return false;
                            setRes(makeBool(looseEq(a, b)));
                            break;
                        }
                        case il::Op::IsNullish: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            setRes(makeBool(bOr(ctx_, ctx_.make_binary(BVOp::Eq, a.kind, kNull_, 1),
                                                ctx_.make_binary(BVOp::Eq, a.kind, kUndef_, 1))));
                            break;
                        }
                        case il::Op::IsNumber: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            setRes(makeBool(ctx_.make_binary(BVOp::Eq, a.kind, kNum_, 1)));
                            break;
                        }
                        case il::Op::TypeOfIs: {
                            RichVal a;
                            if (!getOpAt(0, a) || !rejectTdzUse(a)) return false;
                            BVNodeId r = zero1_;
                            switch (inst.immI32) {
                                case il::kTypeOfUndefined: r = ctx_.make_binary(BVOp::Eq, a.kind, kUndef_, 1); break;
                                case il::kTypeOfObject:    r = ctx_.make_binary(BVOp::Eq, a.kind, kNull_, 1); break;
                                case il::kTypeOfBoolean:   r = ctx_.make_binary(BVOp::Eq, a.kind, kBool_, 1); break;
                                case il::kTypeOfNumber:    r = ctx_.make_binary(BVOp::Eq, a.kind, kNum_, 1); break;
                                default:                   r = zero1_; break;
                            }
                            setRes(makeBool(r));
                            break;
                        }
                        case il::Op::EnvGet: {
                            const size_t si = envLayout.slotIndex.at({envBaseDepth + inst.envDepth, inst.envIndex});
                            const auto& sl = curEnv[si];
                            const auto& ns = ctx_.nodes();
                            if (!(ns[sl.isTdz].op == BVOp::Const && ns[sl.isTdz].imm == 0)) {
                                reasonOut = "env.get on potentially uninitialized TDZ slot is unsupported";
                                return false;
                            }
                            setRes({sl.val, sl.kind, zero1_, 0, false});
                            break;
                        }
                        case il::Op::EnvGetTdz: {
                            const size_t si = envLayout.slotIndex.at({envBaseDepth + inst.envDepth, inst.envIndex});
                            const auto& sl = curEnv[si];
                            BVNodeId tdzThrow = bAnd(ctx_, curCond, sl.isTdz);
                            if (!routeThrow(bi, lvl, blk.handler, tdzThrow, makeTdzErr(), vals, curEnv)) return false;
                            curCond = bAnd(ctx_, curCond, bNot(ctx_, sl.isTdz));
                            setRes({sl.val, sl.kind, zero1_, 0, false});
                            break;
                        }
                        case il::Op::EnvSet: {
                            RichVal v;
                            if (!getOpAt(1, v) || !rejectTdzUse(v)) return false;
                            const size_t si = envLayout.slotIndex.at({envBaseDepth + inst.envDepth, inst.envIndex});
                            auto& sl = curEnv[si];
                            sl.val = ctx_.make_ite(curCond, v.val, sl.val);
                            sl.kind = ctx_.make_ite(curCond, v.kind, sl.kind);
                            sl.isTdz = ctx_.make_ite(curCond, zero1_, sl.isTdz);
                            break;
                        }
                        case il::Op::EnvInitTdz: {
                            const size_t si = envLayout.slotIndex.at({envBaseDepth + inst.envDepth, inst.envIndex});
                            curEnv[si].isTdz = ctx_.make_ite(curCond, one1_, curEnv[si].isTdz);
                            break;
                        }
                        case il::Op::Call: {
                            const il::Function& callee = mod_.functions[inst.calleeIndex];
                            size_t firstArg = 0;
                            uint32_t calleeBase = envBaseDepth;
                            if (callee.needsEnv) {
                                firstArg = 1;
                                if (inst.callEnvHops != il::Instruction::kNoEnvHops) calleeBase += insCallHops(inst);
                            }
                            std::vector<RichVal> cargs;
                            for (size_t oi = firstArg; oi < inst.operands.size(); ++oi) {
                                RichVal v;
                                if (!getOp(inst.operands[oi], v)) return false;
                                cargs.push_back(v);
                            }
                            RichIlOutcome sub;
                            if (!evalFunction(callee, cargs, curCond, envLayout, curEnv, calleeBase, depth + 1, sub, reasonOut)) {
                                return false;
                            }
                            accExceed = bOr(ctx_, accExceed, bAnd(ctx_, curCond, sub.exceed));
                            if (!routeThrow(bi, lvl, blk.handler, bAnd(ctx_, curCond, sub.threw),
                                            sub.thrown, vals, sub.throwEnv)) {
                                return false;
                            }
                            curCond = bAnd(ctx_, curCond, bAnd(ctx_, bNot(ctx_, sub.threw), bNot(ctx_, sub.exceed)));
                            curEnv = std::move(sub.normalEnv);
                            setRes(sub.ret);
                            break;
                        }
                        case il::Op::Throw: {
                            RichVal tv = makeUndef();
                            if (!inst.operands.empty() && !getOp(inst.operands[0], tv)) return false;
                            if (!routeThrow(bi, lvl, blk.handler, curCond, tv, vals, curEnv)) return false;
                            curCond = zero1_;
                            break;
                        }
                        case il::Op::Jump:
                            if (!routeEdge(bi, lvl, curCond, inst.target, vals, curEnv, nullptr)) return false;
                            curCond = zero1_;
                            break;
                        case il::Op::Branch: {
                            RichVal cv;
                            if (!getOpAt(0, cv) || !rejectTdzUse(cv)) return false;
                            BVNodeId c1 = toBoolean(cv);
                            if (!routeEdge(bi, lvl, bAnd(ctx_, curCond, c1), inst.target, vals, curEnv, nullptr)) return false;
                            if (!routeEdge(bi, lvl, bAnd(ctx_, curCond, bNot(ctx_, c1)), inst.elseTarget, vals, curEnv, nullptr)) return false;
                            curCond = zero1_;
                            break;
                        }
                        case il::Op::Ret: {
                            RichVal rv = makeUndef();
                            if (!inst.operands.empty() && !getOp(inst.operands[0], rv)) return false;
                            if (!anyRet) {
                                anyRet = true;
                                accRet = rv;
                                accNormalEnv = curEnv;
                            } else {
                                accRet = mergeVal(curCond, rv, accRet);
                                mergeEnv(accNormalEnv, curCond, curEnv);
                            }
                            curCond = zero1_;
                            break;
                        }
                        default:
                            reasonOut = std::string("unhandled IL opcode in rich symbolic execution: ") + il::opName(inst.op);
                            return false;
                    }
                }
            }
        }

        if (!anyRet && accThrew == zero1_ && accExceed == zero1_) {
            reasonOut = "IL function has no reachable return or throw";
            return false;
        }
        out.ret = accRet;
        out.threw = accThrew;
        out.thrown = accThrown;
        out.exceed = accExceed;
        out.normalEnv = std::move(accNormalEnv);
        out.throwEnv = std::move(accThrowEnv);
        return true;
    }

private:
    BVContext& ctx_;
    const il::Module& mod_;
    const CertifiedIlTvOptions& opts_;
    BVNodeId zero1_ = 0, one1_ = 0, zero64_ = 0, nan64_ = 0;
    BVNodeId kNum_ = 0, kBool_ = 0, kUndef_ = 0, kNull_ = 0;

    static uint32_t insCallHops(const il::Instruction& inst) noexcept { return inst.callEnvHops; }

    RichVal makeNum(BVNodeId f64) const { return {f64, kNum_, zero1_, 0, false}; }
    RichVal makeI32(BVNodeId v32) const {
        return {ctx_.make_unary(BVOp::SiToFp, ctx_.make_sext(v32, 32), 64), kNum_, zero1_, v32, true};
    }
    RichVal makeBool(BVNodeId b1) const { return {ctx_.make_zext(b1, 63), kBool_, zero1_, 0, false}; }
    RichVal makeUndef() const { return {zero64_, kUndef_, zero1_, 0, false}; }
    RichVal makeNull() const { return {zero64_, kNull_, zero1_, 0, false}; }
    RichVal makeTdzErr() const { return {zero64_, kUndef_, one1_, 0, false}; }

    RichVal mergeVal(BVNodeId cond, const RichVal& a, const RichVal& b) const {
        RichVal r;
        r.val = (a.val == b.val) ? a.val : ctx_.make_ite(cond, a.val, b.val);
        r.kind = (a.kind == b.kind) ? a.kind : ctx_.make_ite(cond, a.kind, b.kind);
        r.isTdzErr = (a.isTdzErr == b.isTdzErr) ? a.isTdzErr : ctx_.make_ite(cond, a.isTdzErr, b.isTdzErr);
        if (a.isI32 && b.isI32) {
            r.isI32 = true;
            r.i32Val = (a.i32Val == b.i32Val) ? a.i32Val : ctx_.make_ite(cond, a.i32Val, b.i32Val);
        }
        return r;
    }

    BVNodeId toBoolean(const RichVal& v) const {
        BVNodeId isNum = ctx_.make_binary(BVOp::Eq, v.kind, kNum_, 1);
        BVNodeId isBool = ctx_.make_binary(BVOp::Eq, v.kind, kBool_, 1);
        return bOr(ctx_, bAnd(ctx_, isNum, jsBoolTruth(ctx_, v.val)),
                   bAnd(ctx_, isBool, ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1)));
    }

    BVNodeId toNumber(const RichVal& v) const {
        BVNodeId isNum = ctx_.make_binary(BVOp::Eq, v.kind, kNum_, 1);
        BVNodeId isBool = ctx_.make_binary(BVOp::Eq, v.kind, kBool_, 1);
        BVNodeId isNull = ctx_.make_binary(BVOp::Eq, v.kind, kNull_, 1);
        BVNodeId boolNum = ctx_.make_ite(ctx_.make_binary(BVOp::Ne, v.val, zero64_, 1), makeF64ConstNode(ctx_, 1.0), zero64_);
        return ctx_.make_ite(isNum, v.val, ctx_.make_ite(isBool, boolNum, ctx_.make_ite(isNull, zero64_, nan64_)));
    }

    BVNodeId toInt32(const RichVal& v) const { return v.isI32 ? v.i32Val : evalFloatToInt32Node(ctx_, toNumber(v)); }

    BVNodeId strictEq(const RichVal& a, const RichVal& b) const {
        BVNodeId sameK = ctx_.make_binary(BVOp::Eq, a.kind, b.kind, 1);
        BVNodeId isNum = ctx_.make_binary(BVOp::Eq, a.kind, kNum_, 1);
        BVNodeId isBool = ctx_.make_binary(BVOp::Eq, a.kind, kBool_, 1);
        BVNodeId numEq = ctx_.make_binary(BVOp::FEq, a.val, b.val, 1);
        BVNodeId boolEq = ctx_.make_binary(BVOp::Eq, ctx_.make_binary(BVOp::Ne, a.val, zero64_, 1),
                                           ctx_.make_binary(BVOp::Ne, b.val, zero64_, 1), 1);
        return bAnd(ctx_, sameK, ctx_.make_ite(isNum, numEq, ctx_.make_ite(isBool, boolEq, one1_)));
    }

    BVNodeId looseEq(const RichVal& a, const RichVal& b) const {
        BVNodeId aNull = bOr(ctx_, ctx_.make_binary(BVOp::Eq, a.kind, kNull_, 1), ctx_.make_binary(BVOp::Eq, a.kind, kUndef_, 1));
        BVNodeId bNull = bOr(ctx_, ctx_.make_binary(BVOp::Eq, b.kind, kNull_, 1), ctx_.make_binary(BVOp::Eq, b.kind, kUndef_, 1));
        return bOr(ctx_, bAnd(ctx_, aNull, bNull),
                   bAnd(ctx_, bAnd(ctx_, bNot(ctx_, aNull), bNot(ctx_, bNull)),
                        ctx_.make_binary(BVOp::FEq, toNumber(a), toNumber(b), 1)));
    }
};


bool runRichIlSymbolic(BVContext& ctx, const il::Module& mod, const il::Function& fn,
                       const std::vector<RichVal>& callerArgs, const RichEnvState& envLayout,
                       const CertifiedIlTvOptions& opts, RichIlOutcome& out, std::string& reasonOut) {
    RichIlSymExec exec(ctx, mod, opts);
    return exec.evalFunction(fn, callerArgs, ctx.make_const(1, 1), envLayout, envLayout.slots, 0, 0, out, reasonOut);
}

}  // namespace bronze::check::rich_detail
