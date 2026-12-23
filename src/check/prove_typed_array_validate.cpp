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

constexpr uint32_t kMaxTaCallDepth = 4;

bool parseCanonicalIndexKey(std::string_view key, uint32_t& outIdx) noexcept {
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

bool isSupportedMathMethod(std::string_view m) noexcept {
    return m == "abs" || m == "min" || m == "max" || m == "imul" ||
           m == "clz32" || m == "sign" || m == "fround" || m == "trunc" ||
           m == "floor" || m == "ceil" || m == "round";
}

bool isSupportedMathFn(int32_t imm) noexcept {
    switch (static_cast<il::Intrinsic>(imm)) {
        case il::Intrinsic::MathAbs:
        case il::Intrinsic::MathFloor:
        case il::Intrinsic::MathCeil:
        case il::Intrinsic::MathTrunc:
        case il::Intrinsic::MathRound:
        case il::Intrinsic::MathSign:
        case il::Intrinsic::MathFround:
        case il::Intrinsic::MathMin:
        case il::Intrinsic::MathMax:
        case il::Intrinsic::MathImul:
        case il::Intrinsic::MathClz32:
            return true;
        default:
            return false;
    }
}

bool isPureScalarIlOp(il::Op op) noexcept {
    switch (op) {
        case il::Op::ConstF64:
        case il::Op::ConstI32:
        case il::Op::ConstBool:
        case il::Op::ConstUndefined:
        case il::Op::ConstNull:
        case il::Op::Add:
        case il::Op::Sub:
        case il::Op::Neg:
        case il::Op::Mul:
        case il::Op::Div:
        case il::Op::ToNumeric:
        case il::Op::NumericStep:
        case il::Op::ToInt32:
        case il::Op::BitAnd:
        case il::Op::BitOr:
        case il::Op::BitXor:
        case il::Op::Shl:
        case il::Op::Shr:
        case il::Op::UShr:
        case il::Op::BitNot:
        case il::Op::CmpLt:
        case il::Op::CmpGt:
        case il::Op::CmpLe:
        case il::Op::CmpGe:
        case il::Op::CmpEq:
        case il::Op::CmpNe:
        case il::Op::NumTruthy:
        case il::Op::StrictEq:
        case il::Op::LooseEq:
        case il::Op::RelLt:
        case il::Op::RelGt:
        case il::Op::RelLe:
        case il::Op::RelGe:
        case il::Op::IsNullish:
        case il::Op::IsNumber:
        case il::Op::InBounds:
        case il::Op::Box:
        case il::Op::Unbox:
        case il::Op::UnboxF64:
        case il::Op::UnboxI32:
        case il::Op::I32ToF64:
        case il::Op::Ret:
        case il::Op::Jump:
        case il::Op::Branch:
        case il::Op::KeepAlive:
            return true;
        default:
            return false;
    }
}

bool checkTypedArrayIlFnImpl(const il::Module& mod,
                             const il::Function& fn,
                             const std::unordered_map<uint32_t, int>& srcParamToSlot,
                             const std::vector<CertifiedTypedArrayParam>& allSpecs,
                             bool allowDynamicMathAndFuncRef,
                             std::unordered_set<uint32_t>& visiting,
                             uint32_t depth,
                             std::string& reasonOut) {
    if (fn.isExternal || fn.isEntryPoint || fn.blocks.empty()) {
        reasonOut = "IL function is external, entry-point, or empty";
        return false;
    }
    if (fn.hasRestParam || fn.needsArguments) {
        reasonOut = "rest/arguments unsupported in TypedArray certified TV";
        return false;
    }
    if (depth > 0 && (fn.needsEnv || fn.needsThis)) {
        reasonOut = "helper function captures env/this in TypedArray certified TV";
        return false;
    }

    const size_t firstSrc = fn.firstSourceParam();
    auto usesImplicit = [&](const std::vector<il::ValueId>& ids) {
        for (il::ValueId id : ids) if (id < firstSrc) return true;
        return false;
    };

    // Map ValueId -> TypedArray slot index (>= 0) if this SSA value holds a TypedArray handle.
    std::unordered_map<il::ValueId, int> taSlots;
    for (const auto& [srcIdx, slot] : srcParamToSlot) {
        taSlots[static_cast<il::ValueId>(firstSrc + srcIdx)] = slot;
    }

    std::unordered_set<il::ValueId> mathGlobals;
    std::unordered_map<il::ValueId, uint32_t> funcRefTargets;

    // Fixed-point propagate TypedArray slots through Box/Unbox and block parameters.
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& blk : fn.blocks) {
            for (const auto& inst : blk.instructions) {
                if ((inst.op == il::Op::Box || inst.op == il::Op::Unbox) &&
                    !inst.operands.empty() && inst.result != il::kNoValue) {
                    auto it = taSlots.find(inst.operands[0]);
                    if (it != taSlots.end()) {
                        auto [insIt, inserted] = taSlots.emplace(inst.result, it->second);
                        if (inserted) {
                            changed = true;
                        } else if (insIt->second != it->second) {
                            reasonOut = "conflicting TypedArray aliases merged in SSA value";
                            return false;
                        }
                    }
                }
                auto propEdge = [&](const il::BlockTarget& t) -> bool {
                    if (t.block == il::kNoBlock || t.block >= fn.blocks.size()) return true;
                    const auto& dst = fn.blocks[t.block];
                    const size_t n = std::min(t.args.size(), dst.params.size());
                    for (size_t i = 0; i < n; ++i) {
                        auto it = taSlots.find(t.args[i]);
                        if (it != taSlots.end()) {
                            auto [insIt, inserted] = taSlots.emplace(dst.params[i].id, it->second);
                            if (inserted) {
                                changed = true;
                            } else if (insIt->second != it->second) {
                                reasonOut = "conflicting TypedArray aliases merged at block parameter";
                                return false;
                            }
                        }
                    }
                    return true;
                };
                if (!propEdge(inst.target) || !propEdge(inst.elseTarget)) return false;
            }
        }
    }

    // Verify block parameter consistency: if a block param is a TypedArray slot, every
    // incoming edge must supply the exact same TypedArray slot.
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            auto checkEdge = [&](const il::BlockTarget& t) -> bool {
                if (t.block == il::kNoBlock || t.block >= fn.blocks.size()) return true;
                const auto& dst = fn.blocks[t.block];
                const size_t n = std::min(t.args.size(), dst.params.size());
                for (size_t i = 0; i < n; ++i) {
                    auto dstIt = taSlots.find(dst.params[i].id);
                    auto argIt = taSlots.find(t.args[i]);
                    if ((dstIt != taSlots.end()) != (argIt != taSlots.end()) ||
                        (dstIt != taSlots.end() && dstIt->second != argIt->second)) {
                        reasonOut = "TypedArray handle mixed with non-TypedArray or distinct alias at CFG join";
                        return false;
                    }
                }
                return true;
            };
            if (!checkEdge(inst.target) || !checkEdge(inst.elseTarget)) return false;
        }
    }

    // Pass 1: validate opcodes & collect Math/FunctionRef tokens.
    for (const auto& blk : fn.blocks) {
        if (blk.handler != il::kNoBlock) {
            reasonOut = "exception handler blocks unsupported in TypedArray certified TV";
            return false;
        }
        for (const auto& inst : blk.instructions) {
            if (usesImplicit(inst.operands) || usesImplicit(inst.target.args) || usesImplicit(inst.elseTarget.args)) {
                reasonOut = "implicit env/this references unsupported in TypedArray certified TV";
                return false;
            }
            switch (inst.op) {
                case il::Op::GlobalGet:
                    if (allowDynamicMathAndFuncRef && mod.mathPinned &&
                        inst.keyIndex < mod.keyConstants.size() &&
                        mod.keyConstants[inst.keyIndex] == "Math") {
                        if (inst.result != il::kNoValue) mathGlobals.insert(inst.result);
                        continue;
                    }
                    reasonOut = "unsupported global.get in TypedArray certified TV";
                    return false;
                case il::Op::FunctionRef:
                    if (allowDynamicMathAndFuncRef && inst.result != il::kNoValue &&
                        inst.calleeIndex < mod.functions.size()) {
                        funcRefTargets[inst.result] = inst.calleeIndex;
                        continue;
                    }
                    reasonOut = "unsupported func.ref in TypedArray certified TV";
                    return false;
                case il::Op::MathFn: {
                    const auto* info = il::intrinsicInfo(inst.immI32);
                    if (isSupportedMathFn(inst.immI32) && info != nullptr &&
                        inst.operands.size() == static_cast<size_t>(info->arity)) {
                        continue;
                    }
                    reasonOut = "unsupported math.* intrinsic or arity mismatch in TypedArray certified TV";
                    return false;
                }
                case il::Op::InBounds:
                    if (inst.immI32 < 0) {
                        reasonOut = "negative span in in.bounds unsupported in TypedArray certified TV";
                        return false;
                    }
                    continue;
                case il::Op::MethodCall:
                    if (!allowDynamicMathAndFuncRef) {
                        reasonOut = "method.call unsupported in IL==MIR TypedArray certified TV";
                        return false;
                    }
                    continue;
                case il::Op::DynamicCall:
                    if (!allowDynamicMathAndFuncRef) {
                        reasonOut = "call.dynamic unsupported in IL==MIR TypedArray certified TV";
                        return false;
                    }
                    continue;
                case il::Op::Call:
                case il::Op::ElemGet:
                case il::Op::ElemSet:
                case il::Op::PropGet:
                case il::Op::PropSet:
                case il::Op::IsTypedArray:
                case il::Op::TypedLength:
                case il::Op::TypedLoad:
                case il::Op::TypedStore:
                    continue;
                default:
                    if (!isPureScalarIlOp(inst.op) || (inst.op == il::Op::Box && inst.operands.empty())) {
                        reasonOut = std::string("unsupported IL op in TypedArray certified TV: ") +
                                    il::opName(inst.op);
                        return false;
                    }
                    break;
            }
        }
    }

    auto isSpecial = [&](il::ValueId id) {
        return mathGlobals.count(id) > 0 || funcRefTargets.count(id) > 0;
    };
    auto isTa = [&](il::ValueId id) { return taSlots.count(id) > 0; };

    auto validateCallee = [&](uint32_t calleeIdx, const std::vector<il::ValueId>& callArgs) -> bool {
        if (depth >= kMaxTaCallDepth || calleeIdx >= mod.functions.size()) {
            reasonOut = "helper call depth or callee index invalid in TypedArray certified TV";
            return false;
        }
        if (!visiting.insert(calleeIdx).second) {
            reasonOut = "recursive helper call unsupported in TypedArray certified TV";
            return false;
        }
        const auto& calleeFn = mod.functions[calleeIdx];
        std::unordered_map<uint32_t, int> subSlots;
        for (size_t i = 0; i < callArgs.size(); ++i) {
            auto it = taSlots.find(callArgs[i]);
            if (it != taSlots.end()) {
                if (i >= calleeFn.callerParamCount()) {
                    visiting.erase(calleeIdx);
                    reasonOut = "TypedArray passed as extra argument unsupported";
                    return false;
                }
                subSlots[static_cast<uint32_t>(i)] = it->second;
            }
        }
        const bool ok = checkTypedArrayIlFnImpl(
            mod, calleeFn, subSlots, allSpecs, allowDynamicMathAndFuncRef, visiting, depth + 1, reasonOut);
        visiting.erase(calleeIdx);
        return ok;
    };

    // Pass 2: verify TypedArray and Math/FunctionRef handles never escape.
    for (const auto& blk : fn.blocks) {
        for (const auto& inst : blk.instructions) {
            for (il::ValueId id : inst.target.args) {
                if (isSpecial(id)) {
                    reasonOut = "Math/func.ref token passed across branch edge unsupported";
                    return false;
                }
            }
            for (il::ValueId id : inst.elseTarget.args) {
                if (isSpecial(id)) {
                    reasonOut = "Math/func.ref token passed across branch edge unsupported";
                    return false;
                }
            }
            switch (inst.op) {
                case il::Op::PropGet: {
                    if (inst.operands.size() != 1 || !isTa(inst.operands[0]) ||
                        inst.keyIndex >= mod.keyConstants.size()) {
                        reasonOut = "only TypedArray .length or index prop.get is supported in TypedArray certified TV";
                        return false;
                    }
                    const std::string& key = mod.keyConstants[inst.keyIndex];
                    uint32_t dummyIdx = 0;
                    if (key != "length" && !parseCanonicalIndexKey(key, dummyIdx)) {
                        reasonOut = "only TypedArray .length or index prop.get is supported in TypedArray certified TV";
                        return false;
                    }
                    break;
                }
                case il::Op::PropSet: {
                    if (inst.operands.size() != 2 || !isTa(inst.operands[0]) ||
                        isTa(inst.operands[1]) || isSpecial(inst.operands[1]) ||
                        il::isDefineWrite(inst) || inst.keyIndex >= mod.keyConstants.size()) {
                        reasonOut = "only TypedArray numeric-index prop.set with scalar value is supported";
                        return false;
                    }
                    uint32_t dummyIdx = 0;
                    if (!parseCanonicalIndexKey(mod.keyConstants[inst.keyIndex], dummyIdx)) {
                        reasonOut = "only TypedArray numeric-index prop.set is supported in TypedArray certified TV";
                        return false;
                    }
                    break;
                }
                case il::Op::ElemGet: {
                    if (inst.operands.size() != 2 || !isTa(inst.operands[0]) || isTa(inst.operands[1]) ||
                        isSpecial(inst.operands[1])) {
                        reasonOut = "elem.get receiver must be a certified TypedArray and index must be scalar";
                        return false;
                    }
                    break;
                }
                case il::Op::ElemSet: {
                    if (inst.operands.size() != 3 || !isTa(inst.operands[0]) ||
                        isTa(inst.operands[1]) || isTa(inst.operands[2]) ||
                        isSpecial(inst.operands[1]) || isSpecial(inst.operands[2]) ||
                        il::isDefineWrite(inst)) {
                        reasonOut = "elem.set receiver must be a certified TypedArray with scalar index and value";
                        return false;
                    }
                    break;
                }
                case il::Op::IsTypedArray:
                case il::Op::TypedLength: {
                    if (inst.operands.size() != 1 || !isTa(inst.operands[0])) {
                        reasonOut = "is.typed_array / typed.length requires certified TypedArray operand";
                        return false;
                    }
                    break;
                }
                case il::Op::TypedLoad: {
                    if (inst.operands.size() != 2 || !isTa(inst.operands[0]) ||
                        isTa(inst.operands[1]) || isSpecial(inst.operands[1])) {
                        reasonOut = "typed.load requires certified TypedArray and scalar index";
                        return false;
                    }
                    const int slot = taSlots.at(inst.operands[0]);
                    if (slot < 0 || static_cast<size_t>(slot) >= allSpecs.size() ||
                        inst.immI32 != taAbiKind(allSpecs[slot].kind)) {
                        reasonOut = "typed.load element kind disagrees with certified TypedArray contract";
                        return false;
                    }
                    if (inst.type == il::Type::I32 &&
                        (allSpecs[slot].kind == CertifiedTypedArrayKind::Uint32 ||
                         allSpecs[slot].kind == CertifiedTypedArrayKind::Float32)) {
                        reasonOut = "typed.load with I32 result type unsupported for Uint32/Float32 TypedArray";
                        return false;
                    }
                    break;
                }
                case il::Op::TypedStore: {
                    if (inst.operands.size() != 3 || !isTa(inst.operands[0]) ||
                        isTa(inst.operands[1]) || isTa(inst.operands[2]) ||
                        isSpecial(inst.operands[1]) || isSpecial(inst.operands[2])) {
                        reasonOut = "typed.store requires certified TypedArray with scalar index and value";
                        return false;
                    }
                    const int slot = taSlots.at(inst.operands[0]);
                    if (slot < 0 || static_cast<size_t>(slot) >= allSpecs.size() ||
                        inst.immI32 != taAbiKind(allSpecs[slot].kind)) {
                        reasonOut = "typed.store element kind disagrees with certified TypedArray contract";
                        return false;
                    }
                    break;
                }
                case il::Op::Box:
                case il::Op::Unbox:
                case il::Op::KeepAlive: {
                    for (il::ValueId id : inst.operands) {
                        if (isSpecial(id)) {
                            reasonOut = "Math/func.ref token used in box/unbox/keepalive unsupported";
                            return false;
                        }
                    }
                    break;
                }
                case il::Op::MethodCall: {
                    if (inst.operands.empty() || !mathGlobals.count(inst.operands[0]) ||
                        inst.keyIndex >= mod.keyConstants.size() ||
                        !isSupportedMathMethod(mod.keyConstants[inst.keyIndex])) {
                        reasonOut = "unsupported method.call in TypedArray certified TV";
                        return false;
                    }
                    for (size_t oi = 1; oi < inst.operands.size(); ++oi) {
                        if (isTa(inst.operands[oi]) || isSpecial(inst.operands[oi])) {
                            reasonOut = "TypedArray/special value passed to Math method unsupported";
                            return false;
                        }
                    }
                    break;
                }
                case il::Op::Call: {
                    for (il::ValueId id : inst.operands) {
                        if (isSpecial(id)) {
                            reasonOut = "Math/func.ref token passed as call argument unsupported";
                            return false;
                        }
                    }
                    if (!validateCallee(inst.calleeIndex, inst.operands)) return false;
                    break;
                }
                case il::Op::DynamicCall: {
                    if (inst.operands.size() < 2) {
                        reasonOut = "unsupported call.dynamic in TypedArray certified TV";
                        return false;
                    }
                    auto fit = funcRefTargets.find(inst.operands[0]);
                    if (fit == funcRefTargets.end()) {
                        reasonOut = "unsupported indirect call.dynamic in TypedArray certified TV";
                        return false;
                    }
                    if (isTa(inst.operands[1]) || isSpecial(inst.operands[1])) {
                        reasonOut = "TypedArray/special value as thisArg in call.dynamic unsupported";
                        return false;
                    }
                    std::vector<il::ValueId> callArgs;
                    for (size_t oi = 2; oi < inst.operands.size(); ++oi) {
                        if (isSpecial(inst.operands[oi])) {
                            reasonOut = "Math/func.ref token passed as call argument unsupported";
                            return false;
                        }
                        callArgs.push_back(inst.operands[oi]);
                    }
                    if (!validateCallee(fit->second, callArgs)) return false;
                    break;
                }
                default: {
                    for (il::ValueId id : inst.operands) {
                        if (isTa(id) || isSpecial(id)) {
                            reasonOut = std::string("TypedArray or Math/func.ref handle escapes into ") +
                                        il::opName(inst.op);
                            return false;
                        }
                    }
                    break;
                }
            }
        }
    }
    return true;
}

bool checkPureIlForTvImpl(const il::Module& mod,
                          const il::Function& fn,
                          bool floatMode,
                          bool allowDynamicMathAndFuncRef,
                          std::unordered_set<uint32_t>& visiting,
                          uint32_t depth,
                          std::string& reasonOut) {
    if (fn.isExternal || fn.isEntryPoint || fn.blocks.empty()) {
        reasonOut = "IL function is external, entry-point, or empty";
        return false;
    }
    if (fn.hasRestParam || fn.needsArguments) {
        reasonOut = "rest/arguments are unsupported in pure-primitive certified TV";
        return false;
    }
    if (depth > 0 && (fn.needsEnv || fn.needsThis)) {
        reasonOut = "helper function captures env/this in certified TV";
        return false;
    }
    const size_t firstSrc = fn.firstSourceParam();
    auto usesImplicit = [&](const std::vector<il::ValueId>& ids) {
        for (il::ValueId id : ids) if (id < firstSrc) return true;
        return false;
    };
    std::unordered_set<il::ValueId> mathGlobals;
    std::unordered_map<il::ValueId, uint32_t> funcRefTargets;
    auto checkCallee = [&](uint32_t calleeIdx) -> bool {
        if (depth >= kMaxTaCallDepth || calleeIdx >= mod.functions.size()) {
            reasonOut = "helper call depth or callee index invalid in certified TV";
            return false;
        }
        if (!visiting.insert(calleeIdx).second) {
            reasonOut = "recursive helper call unsupported in certified TV";
            return false;
        }
        const bool ok = checkPureIlForTvImpl(
            mod, mod.functions[calleeIdx], floatMode, allowDynamicMathAndFuncRef, visiting, depth + 1, reasonOut);
        visiting.erase(calleeIdx);
        return ok;
    };
    for (const auto& blk : fn.blocks) {
        if (blk.handler != il::kNoBlock) {
            reasonOut = "exception handler blocks unsupported in certified TV";
            return false;
        }
        for (const auto& ins : blk.instructions) {
            if (usesImplicit(ins.operands) || usesImplicit(ins.target.args) || usesImplicit(ins.elseTarget.args)) {
                reasonOut = "references to implicit env/this parameters are unsupported in certified TV";
                return false;
            }
            if (ins.op == il::Op::GlobalGet) {
                if (allowDynamicMathAndFuncRef && floatMode && mod.mathPinned &&
                    ins.keyIndex < mod.keyConstants.size() && mod.keyConstants[ins.keyIndex] == "Math") {
                    if (ins.result != il::kNoValue) mathGlobals.insert(ins.result);
                    continue;
                }
                reasonOut = "global.get unsupported in pure-primitive certified TV";
                return false;
            }
            if (ins.op == il::Op::FunctionRef) {
                if (allowDynamicMathAndFuncRef && ins.result != il::kNoValue && ins.calleeIndex < mod.functions.size()) {
                    funcRefTargets[ins.result] = ins.calleeIndex;
                    continue;
                }
                reasonOut = "func.ref unsupported in pure-primitive certified TV";
                return false;
            }
            if (ins.op == il::Op::MathFn) {
                if (floatMode && isSupportedMathFn(ins.immI32)) continue;
                reasonOut = "unsupported or non-floatMode math.* intrinsic in certified TV";
                return false;
            }
            if (ins.op == il::Op::Call ||
                (allowDynamicMathAndFuncRef && (ins.op == il::Op::MethodCall || ins.op == il::Op::DynamicCall))) {
                continue;
            }
            const bool isExtraPureOp =
                (ins.op == il::Op::Mod || ins.op == il::Op::Pow || ins.op == il::Op::Throw);
            if ((!isPureScalarIlOp(ins.op) && !isExtraPureOp) || ins.op == il::Op::InBounds ||
                (ins.op == il::Op::Box && ins.operands.empty())) {
                reasonOut = std::string("non-primitive IL opcode unsupported in pure-primitive certified TV: ") +
                            il::opName(ins.op);
                return false;
            }
        }
    }
    auto isSpecialToken = [&](il::ValueId id) {
        return mathGlobals.count(id) > 0 || funcRefTargets.count(id) > 0;
    };
    for (const auto& blk : fn.blocks) {
        for (const auto& ins : blk.instructions) {
            for (il::ValueId id : ins.target.args) {
                if (isSpecialToken(id)) {
                    reasonOut = "Math/func.ref token passed across branch edge unsupported";
                    return false;
                }
            }
            for (il::ValueId id : ins.elseTarget.args) {
                if (isSpecialToken(id)) {
                    reasonOut = "Math/func.ref token passed across branch edge unsupported";
                    return false;
                }
            }
            size_t allowedSpecialIdx = SIZE_MAX;
            if (ins.op == il::Op::MethodCall) {
                if (!floatMode || ins.operands.empty() || !mathGlobals.count(ins.operands[0]) ||
                    ins.keyIndex >= mod.keyConstants.size() ||
                    !isSupportedMathMethod(mod.keyConstants[ins.keyIndex])) {
                    reasonOut = "non-primitive method.call unsupported in pure-primitive certified TV";
                    return false;
                }
                allowedSpecialIdx = 0;
            } else if (ins.op == il::Op::Call) {
                if (!checkCallee(ins.calleeIndex)) return false;
            } else if (ins.op == il::Op::DynamicCall) {
                if (ins.operands.size() < 2) {
                    reasonOut = "unsupported dynamic call in pure-primitive certified TV";
                    return false;
                }
                auto fit = funcRefTargets.find(ins.operands[0]);
                if (fit == funcRefTargets.end() || !checkCallee(fit->second)) {
                    if (reasonOut.empty()) reasonOut = "unsupported dynamic call in pure-primitive certified TV";
                    return false;
                }
                allowedSpecialIdx = 0;
            }
            for (size_t oi = 0; oi < ins.operands.size(); ++oi) {
                if (oi == allowedSpecialIdx) continue;
                if (isSpecialToken(ins.operands[oi])) {
                    reasonOut = "Math/func.ref token used as non-callee value unsupported";
                    return false;
                }
            }
        }
    }
    return true;
}

}  // namespace

bool checkPureIlForTv(const il::Module& mod,
                      const il::Function& fn,
                      bool floatMode,
                      bool allowDynamicMathAndFuncRef,
                      std::string& reasonOut) {
    std::unordered_set<uint32_t> visiting;
    for (uint32_t fi = 0; fi < mod.functions.size(); ++fi) {
        if (&mod.functions[fi] == &fn) { visiting.insert(fi); break; }
    }
    return checkPureIlForTvImpl(mod, fn, floatMode, allowDynamicMathAndFuncRef, visiting, 0, reasonOut);
}

bool checkTypedArrayIlFunction(const il::Module& mod,
                               const il::Function& fn,
                               const std::vector<CertifiedTypedArrayParam>& taSpecs,
                               bool allowDynamicMathAndFuncRef,
                               std::string& reasonOut) {
    std::unordered_map<uint32_t, int> srcParamToSlot;
    for (size_t s = 0; s < taSpecs.size(); ++s) {
        srcParamToSlot[taSpecs[s].paramIndex] = static_cast<int>(s);
    }
    std::unordered_set<uint32_t> visiting;
    for (uint32_t fi = 0; fi < mod.functions.size(); ++fi) {
        if (&mod.functions[fi] == &fn) { visiting.insert(fi); break; }
    }
    return checkTypedArrayIlFnImpl(mod, fn, srcParamToSlot, taSpecs, allowDynamicMathAndFuncRef,
                                   visiting, 0, reasonOut);
}


}  // namespace bronze::check
