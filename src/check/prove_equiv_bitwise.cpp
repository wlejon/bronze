#include "check/prove_equiv_sym.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

namespace {
// Whether a UF named `name` is under `root`.
bool coneHasUf(const BVContext& ctx, BVNodeId root, std::string_view name) {
    if (root == 0 || root >= ctx.nodes().size()) return false;
    std::vector<BVNodeId> cone;
    std::vector<uint32_t> vars;
    ctx.compute_cone(root, cone, vars);
    for (BVNodeId id : cone) {
        const auto& n = ctx.nodes()[id];
        if (n.op == BVOp::UF && ctx.uf_symbol_name(n.imm) == name) return true;
    }
    return false;
}
}  // namespace

SymEvalOutcome SymbolicIlBuilder::evalBlockPath(const il::Function& fn,
                                                il::BlockId blockId,
                                                SymState state,
                                                uint32_t steps,
                                                uint32_t inlineDepth,
                                                il::BlockId stopAtBlock,
                                                SymState* outStopState) {
    const uint32_t maxSteps = inModuleInit_ ? kMaxModuleInitSteps : kMaxBlockSteps;
    const uint32_t maxVisits = inModuleInit_ ? kMaxModuleInitVisits : kMaxTotalBlockVisits;
    // Each path that branches is followed in a call of its own: how deep
    // those nest is bounded (the stack is).
    struct NestGuard {
        uint32_t& d;
        explicit NestGuard(uint32_t& n) : d(n) { ++d; }
        ~NestGuard() { --d; }
    } nest(pathNesting_);
    if (pathNesting_ > kMaxPathNesting) {
        if (inModuleInit_) {
            moduleInitPartial_ = true;
            if (moduleInitStop_.empty()) moduleInitStop_ = "its nesting limit";
            initHalted_ = true;
            saveModuleInitSnapshot(state);
            return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
        }
        return {false, "symbolic path limit exceeded", false, zero64_, {}, {}, zero1_, zero1_};
    }
    std::vector<uint8_t> blockInCycle;
    const uint32_t rawLoopBound = inModuleInit_ ? 64u : computeFunctionSymbolicLoopBound(fn, blockInCycle);
    const uint32_t symLoopBound = (inlineDepth > 0 && !inModuleInit_) ? std::min(rawLoopBound, 2u) : rawLoopBound;
    auto checkBackedgeLimit = [&](il::BlockId srcBlk, il::BlockId dstBlk, SymState& st) -> bool {
        if (dstBlk > srcBlk) return true;
        for (auto& [bId, cnt] : st.loopHeaderVisits) {
            if (bId > dstBlk) cnt = 0;
        }
        uint32_t visits = ++st.loopHeaderVisits[dstBlk];
        if (inModuleInit_) return true;
        uint32_t limit = st.symbolicLoopActive ? symLoopBound : 64u;
        if (visits > limit) {
            hitLoopUnrollBound_ = true;
            if (maxLoopBoundUsed_ == 0 || limit < maxLoopBoundUsed_) maxLoopBoundUsed_ = limit;
            return false;
        }
        return true;
    };
    while (true) {
        if (stopAtBlock != il::kNoBlock && blockId == stopAtBlock) {
            if (outStopState) *outStopState = std::move(state);
            return {true, {}, true, zero64_, {}, {}, zero1_, zero1_};
        }
        if (++totalVisits_ > maxVisits) {
            if (inModuleInit_) {
                moduleInitPartial_ = true;
                if (moduleInitStop_.empty()) moduleInitStop_ = "its path limit";
                initHalted_ = true;
                saveModuleInitSnapshot(state);
                return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
            }
            return {false, "symbolic path limit exceeded", false, zero64_, {}, {}, zero1_, zero1_};
        }
        if (steps > maxSteps) {
            if (inModuleInit_) {
                moduleInitPartial_ = true;
                if (moduleInitStop_.empty()) moduleInitStop_ = "its step limit";
                initHalted_ = true;
                saveModuleInitSnapshot(state);
                return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
            }
            hitLoopUnrollBound_ = true;
            if (maxLoopBoundUsed_ == 0 || symLoopBound < maxLoopBoundUsed_) maxLoopBoundUsed_ = symLoopBound;
            return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
        }
        if (blockId >= fn.blocks.size()) {
            return {false, "invalid block target", false, zero64_, {}, {}, zero1_};
        }

        bool jumpedInPlace = false;
        const il::Block& blk = fn.blocks[blockId];
        for (size_t instIdx = 0; instIdx < blk.instructions.size(); ++instIdx) {
            const auto& inst = blk.instructions[instIdx];
            using Op = il::Op;
            if (inst.op == Op::TypeOf && inst.result != il::kNoValue) {
                // Lowering leaves the `typeof` a `typeof x === 'T'` was
                // fused from: unused, it is nothing.
                bool used = false;
                for (const auto& b : fn.blocks) {
                    for (const auto& i2 : b.instructions) {
                        for (il::ValueId u : i2.operands) used = used || u == inst.result;
                        for (il::ValueId u : i2.target.args) used = used || u == inst.result;
                        for (il::ValueId u : i2.elseTarget.args) used = used || u == inst.result;
                    }
                }
                if (!used) {
                    state.values[inst.result] = zero64_;
                    continue;
                }
            }
            if (inst.op == Op::StringInternProbe && inst.operands.size() == 1 && state.typeofOf.count(inst.operands[0])) {
                state.typeofOf[inst.result] = state.typeofOf[inst.operands[0]];
                state.values[inst.result] = zero64_;
                continue;
            }
            noteUndefUses(inst, state);
            if ((!initChangedNames_.empty() || !initFrozen_.empty()) && touchesInitChanged(state, inst)) {
                // An object init changed in a way not followed: in init, a
                // read of it is this version's own and a set of it skipped;
                // after, not decided.
                if (!inModuleInit_) {
                    return {false, "an object module init changed with Object.defineProperty (or such) is read or set",
                            false, zero64_, {}, {}, zero1_, zero1_};
                }
                if (inst.op != Op::PropGet && inst.op != Op::ElemGet && inst.op != Op::In &&
                    inst.op != Op::ForInKeys && inst.op != Op::ObjectRest) {
                    initSkipped(state, "a set or call of an object it changed with Object.defineProperty (or such)");
                }
                initGuessInto(state, inst.result);
                continue;
            }
            if (evalOnOpaque(inst, state)) continue;
            if (std::string why = opaqueUseRefusal(inst, state); !why.empty()) {
                // An operation on a value from outside whose type is not
                // known (`r[k]`, `r + 1`, `x instanceof R`): what it does
                // depends on that value (a getter, valueOf, a proxy may run),
                // so it is a call outside given its operands, named for it.
                bool asCall = false;
                switch (inst.op) {
                    case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
                    case Op::ConcatAppend: case Op::ElemGet: case Op::ElemSet: case Op::PropGet:
                    case Op::PropSet: case Op::InstanceOf: case Op::In: {
                        std::string opKey = il::opName(inst.op);
                        if (inst.op == Op::PropGet || inst.op == Op::PropSet) {
                            if (inst.keyIndex >= mod_.keyConstants.size()) break;
                            opKey += " ." + mod_.keyConstants[inst.keyIndex];
                        }
                        SymState probe = state;
                        const SymEvalOutcome out = evalOpaqueCall(inst, "(" + opKey + ")", opKey, il::kNoValue,
                                                                  inst.operands, probe, why, false, true);
                        if (out.supported) {
                            state = std::move(probe);
                            if (inst.op == Op::ElemSet && !inst.operands.empty())
                                state.arrayValues.erase(inst.operands[0]);
                            asCall = true;
                        }
                        break;
                    }
                    default:
                        break;
                }
                if (asCall) continue;
                // In init: what it makes is this version's own, and what it
                // may do (a getter, a set) is skipped.
                if (inModuleInit_ && (inst.result != il::kNoValue || inst.op == Op::PropSet ||
                                      inst.op == Op::ElemSet || inst.op == Op::PropDelete ||
                                      inst.op == Op::ElemDelete)) {
                    initSkipped(state, why);
                    initGuessInto(state, inst.result);
                    continue;
                }
                return {false, std::move(why), false, zero64_, {}, {}, zero1_, zero1_};
            }
            switch (inst.op) {
                case Op::ConstI32:
                    state.values[inst.result] = floatMode_
                        ? makeF64ConstNode(ctx_, static_cast<double>(inst.immI32))
                        : ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(inst.immI32)), 64);
                    break;
                case Op::ConstF64: {
                    if (floatMode_) {
                        state.values[inst.result] = makeF64ConstNode(ctx_, inst.immF64);
                        break;
                    }
                    if (std::isnan(inst.immF64) || std::isinf(inst.immF64) || std::trunc(inst.immF64) != inst.immF64) {
                        if (inModuleInit_) {
                            // Each version's own guess: as doubles it is the
                            // number (compareIlFunctionPairRoots retries so).
                            heapTable_.noteInitNeedsFloat();
                            state.values[inst.result] = initGuess(inst.result);
                            break;
                        }
                        return {false, std::isnan(inst.immF64) || std::isinf(inst.immF64)
                                           ? "non-finite floating-point constant"
                                           : "fractional floating-point constant", false, zero64_, {}, {}, zero1_};
                    }
                    state.values[inst.result] = ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(inst.immF64)), 64);
                    break;
                }
                case Op::ConstBool:
                    state.values[inst.result] = (inst.immI32 != 0) ? (floatMode_ ? f64One_ : one64_) : zero64_;
                    break;
                case Op::ConstNull:
                case Op::ConstUndefined:
                    state.values[inst.result] = zero64_;
                    state.undefValues.insert(inst.result);
                    setKind(state, inst.result, kindConst(inst.op == Op::ConstNull ? kKindNull : kKindNullish));
                    break;
                case Op::IsNullish: {
                    const BVNodeId n = inst.operands.empty() ? zero1_ : nullishKind(effKind(state, inst.operands[0]));
                    state.values[inst.result] = n == zero1_ ? zero64_
                                              : n == one1_  ? (floatMode_ ? f64One_ : one64_)
                                                            : ctx_.make_ite(n, floatMode_ ? f64One_ : one64_, zero64_);
                    break;
                }
                case Op::ToInt32:
                    state.values[inst.result] = toSInt32In64(inst.operands.empty() ? zero64_ : getVal(state, inst.operands[0]));
                    break;
                case Op::NumTruthy:
                    state.values[inst.result] = toBV64(toBool1(inst.operands.empty() ? zero64_ : getVal(state, inst.operands[0])));
                    break;
                case Op::Box:
                case Op::Unbox:
                case Op::ToNumeric:
                case Op::ToStr: {
                    if (inst.op == Op::ToStr && heapTable_.numericParams() && !inst.operands.empty() &&
                        !state.heap.isStringValue(inst.operands[0])) {
                        return {false, kNumberToStringReason, false, zero64_, {}, {}, zero1_};
                    }
                    if (!inst.operands.empty()) {
                        il::ValueId src = inst.operands[0];
                        state.values[inst.result] = toBV64(getVal(state, src));
                        state.heap.propagateAlias(src, inst.result);
                        if (state.arrayValues.count(src)) state.arrayValues[inst.result] = state.arrayValues[src];
                        if (state.funcRefs.count(src)) state.funcRefs[inst.result] = state.funcRefs[src];
                        if (state.funcEnvs.count(src)) state.funcEnvs[inst.result] = state.funcEnvs[src];
                        if (state.ctorOf.count(src)) state.ctorOf[inst.result] = state.ctorOf[src];
                        if (state.globalRefs.count(src)) state.globalRefs[inst.result] = state.globalRefs[src];
                        if (state.envIds.count(src)) state.envIds[inst.result] = state.envIds[src];
                        if (state.undefValues.count(src)) state.undefValues.insert(inst.result);
                        if (inst.op != Op::ToNumeric && state.hashedStrings.count(src)) {
                            state.hashedStrings.insert(inst.result);
                        }
                        if (inst.op == Op::Box) setKind(state, inst.result, kindOf(state, src));
                        // To a boolean: undefined and null are false, whatever
                        // bits a parameter that may be one holds.
                        if (inst.op == Op::Unbox && inst.type == il::Type::Bool) {
                            const BVNodeId n = nullishKind(kindOf(state, src));
                            if (n != zero1_ && n != one1_) {
                                state.values[inst.result] =
                                    ctx_.make_ite(n, zero64_, toBV64(toBool1(state.values[inst.result])));
                            }
                        }
                    } else if (inst.op == Op::Box && inst.keyIndex < mod_.keyConstants.size()) {
                        evalBoxStringLiteral(mod_.keyConstants[inst.keyIndex], inst.result, state);
                    } else {
                        state.values[inst.result] = zero64_;
                    }
                    break;
                }
                case Op::TypeOf:
                case Op::TypeOfIs: {
                    // `typeof a` only compared with strings: each comparison
                    // is the `typeof.is` test of that string (so a switch on
                    // it is the tests an if chain makes).
                    if (inst.op == Op::TypeOf && !inst.operands.empty() && typeofOnlyCompared(fn, inst.result)) {
                        state.typeofOf[inst.result] = inst.operands[0];
                        state.values[inst.result] = zero64_;
                        break;
                    }
                    if (std::string why = evalTypeOfInst(fn, inst, state, inlineDepth); !why.empty()) {
                        return {false, std::move(why), false, zero64_, {}, {}, zero1_, zero1_};
                    }
                    break;
                }
                case Op::IsObject: {
                    // The receiver is an object (a method is called on one;
                    // a primitive receiver is not modelled), as is an object
                    // the function allocated. Anything else is not known.
                    const il::ValueId op0 = inst.operands.empty() ? il::kNoValue : inst.operands[0];
                    const bool isRecv = op0 != il::kNoValue && op0 == state.receiverId;
                    const bool isLocal = op0 != il::kNoValue && state.heap.lookupObjPath(op0).rfind("__local_", 0) == 0;
                    if (!isRecv && !isLocal) {
                        return {false, "unsupported IL operation: is.object", false, zero64_, {}, {}, zero1_};
                    }
                    state.values[inst.result] = one64_;
                    break;
                }
                case Op::GetNewTarget:
                    if (state.isConstructCall) {
                        state.values[inst.result] = one64_;
                    } else {
                        state.values[inst.result] = zero64_;
                        state.undefValues.insert(inst.result);
                    }
                    break;
                case Op::InstanceOf: {
                    if (inst.operands.size() >= 2) {
                        uint32_t rhsFn = UINT32_MAX;
                        if (state.funcRefs.count(inst.operands[1])) {
                            rhsFn = state.funcRefs[inst.operands[1]];
                        } else {
                            BVNodeId rv = toBV64(getVal(state, inst.operands[1]));
                            if (rv < ctx_.nodes().size() && ctx_.nodes()[rv].op == BVOp::Const &&
                                (ctx_.nodes()[rv].imm >> 48) == 0x00F0u) {
                                rhsFn = static_cast<uint32_t>(ctx_.nodes()[rv].imm & 0xFFFFFFFFu);
                            }
                        }
                        if (rhsFn != UINT32_MAX) {
                            il::ValueId lhsId = inst.operands[0];
                            if (state.ctorOf.count(lhsId)) {
                                bool match = (state.ctorOf[lhsId] == rhsFn);
                                state.values[inst.result] = match ? (floatMode_ ? f64One_ : one64_) : zero64_;
                                break;
                            }
                            if (state.arrayValues.count(lhsId) || state.heap.isStringValue(lhsId) ||
                                state.undefValues.count(lhsId) ||
                                (state.isConstructCall && state.heap.lookupObjPath(lhsId).rfind("__local_", 0) != 0)) {
                                state.values[inst.result] = zero64_;
                                break;
                            }
                        }
                    }
                    if (inModuleInit_) {
                        state.values[inst.result] = initGuess(inst.result);
                        break;
                    }
                    if (heapTable_.opaqueCalls() && inst.operands.size() >= 2) {
                        evalInstanceOfUnknown(inst, state);
                        break;
                    }
                    return {false, "unsupported IL operation: instanceof on unknown object", false, zero64_, {}, {}, zero1_};
                }
                case Op::IsNumber:
                case Op::IsDenseArray:
                case Op::IsPlainArray:
                case Op::IsTypedArray:
                    if (inst.result != il::kNoValue) state.values[inst.result] = one64_;
                    break;
                case Op::ClassExtend:
                    if (!inModuleInit_ && (inst.operands.size() < 2 ||
                        (!state.funcRefs.count(inst.operands[1]) && !state.globalRefs.count(inst.operands[1])))) {
                        return {false, "unsupported IL operation: class.extend", false, zero64_, {}, {}, zero1_};
                    }
                    break;
                case Op::KeepAlive:
                case Op::EnvInitTdz:
                    break;
                case Op::CreateObject:
                    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
                    break;
                case Op::CreateFunction:
                case Op::FunctionRef: {
                    uint32_t capEnv = (inst.op == Op::CreateFunction && !inst.operands.empty() &&
                                       state.envIds.count(inst.operands[0]))
                                          ? state.envIds[inst.operands[0]] : 0;
                    state.funcRefs[inst.result] = inst.calleeIndex;
                    state.funcEnvs[inst.result] = capEnv;
                    state.funcCapturedEnvs[inst.calleeIndex] = capEnv;
                    std::string fnPath = "__fn_" + std::to_string(inst.calleeIndex);
                    state.heap.objPaths[inst.result] = fnPath;
                    uint64_t fnTok = 0x00F0000000000000ULL |
                                     (static_cast<uint64_t>(capEnv & 0xFFFFu) << 32) |
                                     static_cast<uint64_t>(inst.calleeIndex);
                    state.values[inst.result] = ctx_.make_const(fnTok, 64);
                    break;
                }
                case Op::MethodDef: {
                    if (inst.operands.size() >= 2 && inst.keyIndex < mod_.keyConstants.size()) {
                        std::string rPath = state.heap.lookupObjPath(inst.operands[0]);
                        if (!rPath.empty() && state.funcRefs.count(inst.operands[1])) {
                            uint32_t mFn = state.funcRefs[inst.operands[1]];
                            std::string fullKey = rPath + "." + mod_.keyConstants[inst.keyIndex];
                            state.heap.propFuncRefs[fullKey] = mFn;
                            if (state.funcEnvs.count(inst.operands[1])) {
                                state.heap.propFuncEnvs[fullKey] = state.funcEnvs[inst.operands[1]];
                            }
                            if (state.protoToCtor.count(rPath)) {
                                state.funcOwnerCtor[mFn] = state.protoToCtor[rPath];
                            }
                        }
                    }
                    break;
                }
                case Op::PropGet: {
                    if (inst.operands.empty() || inst.keyIndex >= mod_.keyConstants.size()) {
                        return {false, "malformed PropGet", false, zero64_, {}, {}, zero1_};
                    }
                    const std::string& key = mod_.keyConstants[inst.keyIndex];
                    if (key == "constructor" && state.ctorOf.count(inst.operands[0])) {
                        uint32_t cIdx = state.ctorOf[inst.operands[0]];
                        uint32_t capEnv = state.funcCapturedEnvs.count(cIdx) ? state.funcCapturedEnvs[cIdx] : 0;
                        state.funcRefs[inst.result] = cIdx;
                        state.funcEnvs[inst.result] = capEnv;
                        std::string fnPath = "__fn_" + std::to_string(cIdx);
                        state.heap.objPaths[inst.result] = fnPath;
                        uint64_t fnTok = 0x00F0000000000000ULL |
                                         (static_cast<uint64_t>(capEnv & 0xFFFFu) << 32) |
                                         static_cast<uint64_t>(cIdx);
                        state.values[inst.result] = ctx_.make_const(fnTok, 64);
                        break;
                    }
                    auto gIt = state.globalRefs.find(inst.operands[0]);
                    // A field of a global the module set (or under it): read
                    // as any object's.
                    if (gIt != state.globalRefs.end()) {
                        std::string gp = state.heap.lookupObjPath(inst.operands[0]);
                        if (!gp.empty() && state.heap.writtenUnder(state.heap.resolveObjPath(gp), key)) {
                            gIt = state.globalRefs.end();
                        }
                    }
                    if (gIt != state.globalRefs.end()) {
                        BVNodeId gVal = zero64_;
                        bool isMethodRef = false;
                        std::string gErr;
                        if (!tryEvalGlobalPropGetSymbolic(ctx_, gIt->second, key, floatMode_, gVal, isMethodRef, &gErr)) {
                            return {false, gErr, false, zero64_, {}, {}, zero1_};
                        }
                        if (isMethodRef) {
                            const std::string gPath = gIt->second + "." + key;
                            state.globalRefs[inst.result] = gPath;
                            // What the host holds there: the same in both
                            // versions, but no value known (`globalThis.n > 9`
                            // was read as 1 > 9).
                            state.values[inst.result] =
                                floatMode_ ? ctx_.make_uf("host:" + gPath, {}, 64)
                                           : ctx_.make_sext(ctx_.make_uf("host:" + gPath, {}, 32), 32);
                            state.valueKind[inst.result] = ctx_.make_uf("hostkind:" + gPath, {}, kKindWidth);
                            globalValueInWorld(state, inst.result, gPath);
                        } else {
                            state.values[inst.result] = gVal;
                        }
                        break;
                    }
                    std::string rPath = state.heap.lookupObjPath(inst.operands[0]);
                    auto arrIt = state.arrayValues.find(inst.operands[0]);
                    if (arrIt != state.arrayValues.end() && key == "length" &&
                        (rPath.empty() || !state.heap.writes.count(rPath + ".length"))) {
                        state.values[inst.result] = ctx_.make_const(arrIt->second.size(), 64);
                        break;
                    }
                    if (!rPath.empty() && state.heap.propFuncRefs.count(rPath + "." + key)) {
                        state.funcRefs[inst.result] = state.heap.propFuncRefs[rPath + "." + key];
                        if (state.heap.propFuncEnvs.count(rPath + "." + key)) {
                            state.funcEnvs[inst.result] = state.heap.propFuncEnvs[rPath + "." + key];
                        }
                    } else if (state.ctorOf.count(inst.operands[0])) {
                        uint32_t cIdx = state.ctorOf[inst.operands[0]];
                        if (state.ctorToProto.count(cIdx)) {
                            std::string pPath = state.ctorToProto[cIdx] + "." + key;
                            if (state.heap.propFuncRefs.count(pPath)) {
                                state.funcRefs[inst.result] = state.heap.propFuncRefs[pPath];
                                if (state.heap.propFuncEnvs.count(pPath)) {
                                    state.funcEnvs[inst.result] = state.heap.propFuncEnvs[pPath];
                                }
                            }
                        }
                    }
                    if (std::string why = capturedReadRefusal(state, inst.operands[0]); !why.empty()) {
                        return {false, std::move(why), false, zero64_, {}, {}, zero1_};
                    }
                    BVNodeId propVal = zero64_;
                    bool isUndefProp = false;
                    if (!state.heap.evalPropGet(heapTable_, inst.operands[0], key, inst.result, propVal, &isUndefProp)) {
                        if (inModuleInit_) {
                            initSkipped(state, "unsupported PropGet on non-tracked receiver: ." + key);
                            initGuessInto(state, inst.result);
                            break;
                        }
                        // A field of what a call outside may have left in a
                        // field (`host.g(); b.species.share`): an object the
                        // host can reach, of no known type, so its read (a
                        // getter may run) is a call outside given it, as one
                        // of a call's result is.
                        if (leftByCall(getVal(state, inst.operands[0]))) {
                            const std::string opKey = std::string(il::opName(inst.op)) + " ." + key;
                            SymState probe = state;
                            const SymEvalOutcome out = evalOpaqueCall(inst, "(" + opKey + ")", opKey, il::kNoValue,
                                                                      inst.operands, probe, "", false, true);
                            if (out.supported) {
                                state = std::move(probe);
                                break;
                            }
                        }
                        return {false,
                                "unsupported PropGet on non-tracked receiver: ." + key +
                                    (inlineDepth > 0 && !fn.name.empty() ? " (in " + fn.name + ")" : std::string()),
                                false, zero64_, {}, {}, zero1_};
                    }
                    // A function's own prototype, where nothing set it: an
                    // object of that function's (`A.prototype` is not
                    // `B.prototype`, nor undefined).
                    bool ownPrototype = false;
                    if (key == "prototype" && state.funcRefs.count(inst.operands[0])) {
                        uint32_t cIdx = state.funcRefs[inst.operands[0]];
                        std::string pPath = state.heap.lookupObjPath(inst.result);
                        if (!pPath.empty()) {
                            state.protoToCtor[pPath] = cIdx;
                            state.ctorToProto[cIdx] = pPath;
                            state.heap.propFuncRefs[pPath + ".constructor"] = cIdx;
                            state.moduleCtorIdx = cIdx;
                            if (isUndefProp && !state.heap.writes.count(pPath)) {
                                propVal = heapTable_.getObjectToken(pPath);
                                isUndefProp = false;
                                ownPrototype = true;
                            }
                        }
                    }
                    if (propVal < ctx_.nodes().size() && ctx_.nodes()[propVal].op == BVOp::Const &&
                        (ctx_.nodes()[propVal].imm >> 48) == 0x00F0u) {
                        state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[propVal].imm & 0xFFFFFFFFu);
                        state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[propVal].imm >> 32) & 0xFFFFu);
                    }
                    if (isUndefProp) state.undefValues.insert(inst.result);
                    state.values[inst.result] = propVal;
                    loadKind(state, inst.operands[0], key, inst.result);
                    if (ownPrototype) setKind(state, inst.result, kindConst(kKindNumber));
                    if (const BVNodeId rk = effKind(state, inst.operands[0]); rk != kindConst(kKindNumber)) {
                        // A field of undefined or null: it throws.
                        if (const BVNodeId n = nullishKind(rk); n != zero1_) noteThrow(state, n, state.heap);
                    }
                    break;
                }
                case Op::PropSet:
                case Op::DefineOwnAttr: {
                    if (inst.operands.size() < 2 || inst.keyIndex >= mod_.keyConstants.size()) {
                        return {false, "malformed PropSet", false, zero64_, {}, {}, zero1_};
                    }
                    const std::string& key = mod_.keyConstants[inst.keyIndex];
                    BVNodeId valNode = toBV64(getVal(state, inst.operands[1]));
                    std::string rPath = state.heap.lookupObjPath(inst.operands[0]);
                    if (isCapturedPath(state, rPath)) {
                        return {false, "a field of an object a variable of the function that made this one holds is set",
                                false, zero64_, {}, {}, zero1_};
                    }
                    if (!rPath.empty() && state.funcRefs.count(inst.operands[1])) {
                        uint32_t mFn = state.funcRefs[inst.operands[1]];
                        state.heap.propFuncRefs[rPath + "." + key] = mFn;
                        if (state.funcEnvs.count(inst.operands[1])) {
                            state.heap.propFuncEnvs[rPath + "." + key] = state.funcEnvs[inst.operands[1]];
                        }
                        if (key == "constructor") {
                            state.protoToCtor[rPath] = mFn;
                            state.ctorToProto[mFn] = rPath;
                            state.moduleCtorIdx = mFn;
                        } else if (state.protoToCtor.count(rPath)) {
                            state.funcOwnerCtor[mFn] = state.protoToCtor[rPath];
                        }
                    }
                    if (key == "prototype" && state.funcRefs.count(inst.operands[0])) {
                        uint32_t cIdx = state.funcRefs[inst.operands[0]];
                        std::string vPath = state.heap.lookupObjPath(inst.operands[1]);
                        if (!vPath.empty()) {
                            state.protoToCtor[vPath] = cIdx;
                            state.ctorToProto[cIdx] = vPath;
                            state.heap.propFuncRefs[vPath + ".constructor"] = cIdx;
                            state.moduleCtorIdx = cIdx;
                            std::string pref = vPath + ".";
                            for (const auto& [pk, mFn] : state.heap.propFuncRefs) {
                                if (pk.rfind(pref, 0) == 0 && pk != vPath + ".constructor") {
                                    state.funcOwnerCtor[mFn] = cIdx;
                                }
                            }
                        }
                    }
                    auto arrIt = state.arrayValues.find(inst.operands[1]);
                    if (!rPath.empty() && arrIt != state.arrayValues.end()) {
                        state.heap.writes[rPath + "." + key + ".length"] =
                            ctx_.make_const(arrIt->second.size(), 64);
                        for (size_t idx = 0; idx < arrIt->second.size(); ++idx) {
                            state.heap.writes[rPath + "." + key + "." + std::to_string(idx)] =
                                arrIt->second[idx];
                        }
                    }
                    if (!state.heap.evalPropSet(heapTable_, inst.operands[0], key, valNode, inst.operands[1])) {
                        if (auto g = state.globalRefs.find(inst.operands[0]);
                            g != state.globalRefs.end() && setOutside(inst, g->second, key, {inst.operands[1]}, state)) {
                            break;
                        }
                        if (inModuleInit_) {
                            initSkipped(state, "unsupported PropSet on non-tracked receiver: ." + key);
                            break;
                        }
                        return {false, "unsupported PropSet on non-tracked receiver", false, zero64_, {}, {}, zero1_};
                    }
                    storeKind(state, inst.operands[0], key, inst.operands[1]);
                    if (key == "length") state.arrayValues.erase(inst.operands[0]);
                    if (inst.result != il::kNoValue) state.values[inst.result] = valNode;
                    break;
                }
                case Op::ConcatBegin:
                case Op::ConcatAppend:
                    if (heapTable_.numericParams() &&
                        std::any_of(inst.operands.begin(), inst.operands.end(),
                                    [&](il::ValueId v) { return !state.heap.isStringValue(v); })) {
                        return {false, kNumberConcatReason, false, zero64_, {}, {}, zero1_};
                    }
                    if (inst.op == Op::ConcatAppend) {
                        if (inst.operands.size() >= 2) {
                            evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                        }
                    } else if (inst.operands.empty()) {
                        evalBoxStringLiteral("", inst.result, state);
                    } else if (inst.operands.size() == 1) {
                        state.values[inst.result] = toBV64(getVal(state, inst.operands[0]));
                        state.heap.propagateAlias(inst.operands[0], inst.result);
                        if (state.hashedStrings.count(inst.operands[0])) state.hashedStrings.insert(inst.result);
                    } else {
                        evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                    }
                    break;
                case Op::ConcatN:
                    if (heapTable_.numericParams() &&
                        std::any_of(inst.operands.begin(), inst.operands.end(),
                                    [&](il::ValueId v) { return !state.heap.isStringValue(v); })) {
                        return {false, kNumberConcatReason, false, zero64_, {}, {}, zero1_};
                    }
                    // Folded left to right into the result, which each step
                    // reads before it writes.
                    evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                    for (size_t k = 2; k < inst.operands.size(); ++k) {
                        evalStringConcatOp(inst.result, inst.operands[k], inst.result, state);
                    }
                    break;
                case Op::ConcatEnd:
                    if (!inst.operands.empty()) {
                        state.values[inst.result] = toBV64(getVal(state, inst.operands[0]));
                        state.heap.propagateAlias(inst.operands[0], inst.result);
                        if (state.hashedStrings.count(inst.operands[0])) state.hashedStrings.insert(inst.result);
                    }
                    break;
                case Op::NumericStep:
                    state.values[inst.result] = floatMode_
                        ? ctx_.make_binary(BVOp::FAdd, toBV64(getVal(state, inst.operands[0])),
                                           makeF64ConstNode(ctx_, static_cast<double>(inst.immI32)), 64)
                        : ctx_.make_binary(BVOp::Add, toBV64(getVal(state, inst.operands[0])),
                                           ctx_.make_const(static_cast<uint64_t>(static_cast<int64_t>(inst.immI32)), 64));
                    break;
                case Op::Add:
                case Op::Sub:
                case Op::Mul: {
                    auto isStr = [&](il::ValueId v) {
                        return state.heap.isStringValue(v) || state.hashedStrings.count(v) > 0;
                    };
                    if (inst.op == Op::Add && inst.operands.size() >= 2 &&
                        (isStr(inst.operands[0]) || isStr(inst.operands[1]))) {
                        if (heapTable_.numericParams() && !(isStr(inst.operands[0]) && isStr(inst.operands[1]))) {
                            return {false, kNumberConcatReason, false, zero64_, {}, {}, zero1_};
                        }
                        evalStringConcatOp(inst.operands[0], inst.operands[1], inst.result, state);
                        break;
                    }
                    BVNodeId lhs = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId rhs = toBV64(getVal(state, inst.operands[1]));
                    if (floatMode_) {
                        BVNodeId fOut = zero64_;
                        evalFloatBinaryOpSymbolic(ctx_, inst.op, lhs, rhs, fOut);
                        state.values[inst.result] = fOut;
                        break;
                    }
                    BVOp bvOp = (inst.op == Op::Add) ? BVOp::Add : (inst.op == Op::Sub ? BVOp::Sub : BVOp::Mul);
                    auto lIv = getSignedInterval64(ctx_, lhs, heapTable_.domainMin(), heapTable_.domainMax(), 16, &state.heap.refinedIntervals);
                    auto rIv = getSignedInterval64(ctx_, rhs, heapTable_.domainMin(), heapTable_.domainMax(), 16, &state.heap.refinedIntervals);
                    if (bvOp == BVOp::Mul) {
                        auto maxAbs = [](int64_t lo, int64_t hi) -> uint64_t {
                            uint64_t aLo = (lo == INT64_MIN) ? (1ULL << 63) : static_cast<uint64_t>(std::abs(lo));
                            uint64_t aHi = (hi == INT64_MIN) ? (1ULL << 63) : static_cast<uint64_t>(std::abs(hi));
                            return std::max(aLo, aHi);
                        };
                        uint64_t maxAbsL = maxAbs(lIv.smin, lIv.smax);
                        uint64_t maxAbsR = maxAbs(rIv.smin, rIv.smax);
                        if (maxAbsR > 0 && maxAbsL > (1ULL << 62) / maxAbsR) {
                            if (inModuleInit_) {
                            // Each version's own guess: as doubles it is the
                            // number (compareIlFunctionPairRoots retries so).
                            heapTable_.noteInitNeedsFloat();
                            state.values[inst.result] = initGuess(inst.result);
                            break;
                        }
                            return {false, "integer multiplication can exceed 2^53 safe integer range", false, zero64_, {}, {}, zero1_};
                        }
                        BVNodeId prod = ctx_.make_binary(BVOp::Mul, lhs, rhs);
                        if (maxAbsR > 0 && maxAbsL > (1ULL << 53) / maxAbsR) {
                            prod = roundSignedInt64AsDouble(ctx_, prod);
                        }
                        state.values[inst.result] = prod;
                        break;
                    }
                    static constexpr int64_t kMaxSafeAddOperand = (1LL << 52);
                    if (lIv.smin < -kMaxSafeAddOperand || lIv.smax > kMaxSafeAddOperand ||
                        rIv.smin < -kMaxSafeAddOperand || rIv.smax > kMaxSafeAddOperand) {
                        if (inModuleInit_) {
                            // Each version's own guess: as doubles it is the
                            // number (compareIlFunctionPairRoots retries so).
                            heapTable_.noteInitNeedsFloat();
                            state.values[inst.result] = initGuess(inst.result);
                            break;
                        }
                        return {false, "integer addition/subtraction can exceed 2^53 safe integer range", false, zero64_, {}, {}, zero1_};
                    }
                    if (bvOp == BVOp::Add) {
                        const auto& ln = ctx_.nodes()[lhs];
                        const auto& rn = ctx_.nodes()[rhs];
                        if (ln.op == BVOp::SExt && rn.op == BVOp::SExt) {
                            const auto& lc = ctx_.nodes()[ln.a];
                            const auto& rc = ctx_.nodes()[rn.a];
                            bool andOr = (lc.op == BVOp::And && rc.op == BVOp::Or) ||
                                         (lc.op == BVOp::Or && rc.op == BVOp::And);
                            if (andOr && ((lc.a == rc.a && lc.b == rc.b) || (lc.a == rc.b && lc.b == rc.a))) {
                                BVNodeId u = lc.a;
                                BVNodeId v = lc.b;
                                uint32_t extBits = 64 - lc.width;
                                lhs = ctx_.make_sext(u, extBits);
                                rhs = ctx_.make_sext(v, extBits);
                            }
                        }
                    }
                    if (inst.operands.size() >= 2 && bvOp == BVOp::Add) {
                        if (state.heap.divResults.count(inst.operands[1])) {
                            const auto& d = state.heap.divResults[inst.operands[1]];
                            BVNodeId off = (d.intOffset != 0) ? ctx_.make_binary(BVOp::Add, lhs, d.intOffset) : lhs;
                            state.heap.divResults[inst.result] = {d.num, d.den, off};
                        } else if (state.heap.divResults.count(inst.operands[0])) {
                            const auto& d = state.heap.divResults[inst.operands[0]];
                            BVNodeId off = (d.intOffset != 0) ? ctx_.make_binary(BVOp::Add, d.intOffset, rhs) : rhs;
                            state.heap.divResults[inst.result] = {d.num, d.den, off};
                        }
                    }
                    state.values[inst.result] = ctx_.make_binary(bvOp, lhs, rhs);
                    break;
                }
                case Op::Pow: {
                    bool ok = false;
                    BVNodeId lhs = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId rhs = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId r = floatMode_ ? evalFloatPowSymbolic(ctx_, lhs, rhs, ok)
                                            : evalPowSymbolic(ctx_, lhs, rhs, ok,
                                                              heapTable_.domainMin(), heapTable_.domainMax());
                    if (!ok) return {false, "unsupported symbolic exponentiation", false, zero64_, {}, {}, zero1_};
                    state.values[inst.result] = r;
                    break;
                }
                case Op::Div:
                case Op::Mod: {
                    BVNodeId divVal = zero64_;
                    std::string divErr;
                    BVNodeId lhs = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId rhs = toBV64(getVal(state, inst.operands[1]));
                    if (floatMode_) {
                        if (!evalFloatBinaryOpSymbolic(ctx_, inst.op, lhs, rhs, divVal, &divErr)) {
                            return {false, divErr, false, zero64_, {}, {}, zero1_};
                        }
                    } else if (!evalDivOrModSymbolic(ctx_, mod_, fn, blk, instIdx, lhs, rhs, state.heap, divVal, &divErr,
                                                     heapTable_.domainMin(), heapTable_.domainMax())) {
                        return {false, divErr, false, zero64_, {}, {}, zero1_};
                    }
                    state.values[inst.result] = divVal;
                    break;
                }
                case Op::Neg:
                    state.values[inst.result] = ctx_.make_unary(
                        floatMode_ ? BVOp::FNeg : BVOp::Neg, toBV64(getVal(state, inst.operands[0])), 64);
                    break;
                case Op::BitAnd:
                case Op::BitOr:
                case Op::BitXor: {
                    BVNodeId a64 = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId b64 = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a64) : ctx_.make_extract(a64, 31, 0);
                    BVNodeId b32 = floatMode_ ? evalFloatToInt32Node(ctx_, b64) : ctx_.make_extract(b64, 31, 0);
                    BVOp bvOp = (inst.op == Op::BitAnd) ? BVOp::And
                                : (inst.op == Op::BitOr)  ? BVOp::Or : BVOp::Xor;
                    BVNodeId r32 = ctx_.make_binary(bvOp, a32, b32);
                    state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r32, 64) : ctx_.make_sext(r32, 32);
                    break;
                }
                case Op::BitNot: {
                    BVNodeId a64 = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a64) : ctx_.make_extract(a64, 31, 0);
                    BVNodeId r32 = ctx_.make_unary(BVOp::Not, a32);
                    state.values[inst.result] = floatMode_ ? ctx_.make_unary(BVOp::SiToFp, r32, 64) : ctx_.make_sext(r32, 32);
                    break;
                }
                case Op::Shl:
                case Op::Shr:
                case Op::UShr: {
                    BVNodeId a64 = toBV64(getVal(state, inst.operands[0]));
                    BVNodeId b64 = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId a32 = floatMode_ ? evalFloatToInt32Node(ctx_, a64) : ctx_.make_extract(a64, 31, 0);
                    BVNodeId b32 = floatMode_ ? evalFloatToInt32Node(ctx_, b64) : ctx_.make_extract(b64, 31, 0);
                    BVNodeId sh32 = ctx_.make_binary(BVOp::And, b32, ctx_.make_const(31, 32));
                    BVOp shOp = (inst.op == Op::Shl) ? BVOp::Shl
                                                     : (inst.op == Op::Shr ? BVOp::AShr : BVOp::LShr);
                    BVNodeId r32 = ctx_.make_binary(shOp, a32, sh32);
                    if (floatMode_) {
                        state.values[inst.result] = (inst.op == Op::UShr)
                            ? ctx_.make_unary(BVOp::SiToFp, ctx_.make_zext(r32, 32), 64)
                            : ctx_.make_unary(BVOp::SiToFp, r32, 64);
                    } else {
                        state.values[inst.result] = (inst.op == Op::UShr) ? ctx_.make_zext(r32, 32) : ctx_.make_sext(r32, 32);
                    }
                    break;
                }
                case Op::CmpEq:
                case Op::StrictEq:
                case Op::LooseEq:
                case Op::CmpNe: {
                    bool isEq = (inst.op != Op::CmpNe);
                    BVNodeId tVal = floatMode_ ? f64One_ : one64_;
                    // `typeof a` compared with a string: typeof.is of it.
                    if (inst.operands.size() == 2 &&
                        (state.typeofOf.count(inst.operands[0]) || state.typeofOf.count(inst.operands[1]))) {
                        const bool lhs = state.typeofOf.count(inst.operands[0]) > 0;
                        const il::ValueId of = state.typeofOf[inst.operands[lhs ? 0 : 1]];
                        const std::string* lit = stringLiteralOf(fn, inst.operands[lhs ? 1 : 0]);
                        static const char* const kNames[] = {"undefined", "object", "boolean", "number",
                                                             "string", "symbol", "bigint", "function"};
                        int32_t tagIdx = -1;
                        for (int32_t t = 0; lit && t < il::kTypeOfNone; ++t) {
                            if (*lit == kNames[t]) tagIdx = t;
                        }
                        if (tagIdx < 0) {   // no typeof is that string
                            state.values[inst.result] = isEq ? zero64_ : tVal;
                            break;
                        }
                        il::Instruction is = inst;
                        is.op = Op::TypeOfIs;
                        is.operands = {of};
                        is.immI32 = tagIdx;
                        if (std::string why = evalTypeOfInst(fn, is, state, inlineDepth); !why.empty()) {
                            return {false, std::move(why), false, zero64_, {}, {}, zero1_, zero1_};
                        }
                        if (!isEq) {
                            state.values[inst.result] = ctx_.make_ite(toBool1(state.values[inst.result]), zero64_, tVal);
                        }
                        break;
                    }
                    // A value given to the function (a parameter, a field of
                    // one) compared with a string: it may be that string.
                    // Which string it is is one unknown of where it came
                    // from, so it is one string at most (`t === 'a' || t ===
                    // 'b'` is not `t === 'a'`) and the same at every read.
                    // `==` with a string converts (`5 == '5'`, `0 == ''`, an
                    // object's toString): one unknown test of the value (or
                    // where it came from) and the string, the same in both.
                    if (inst.op == Op::LooseEq && inst.operands.size() == 2) {
                        const bool litL = stringLiteralOf(fn, inst.operands[0]) != nullptr;
                        const std::string* lit = stringLiteralOf(fn, inst.operands[litL ? 0 : 1]);
                        const il::ValueId other = inst.operands[litL ? 1 : 0];
                        if (lit && !stringLiteralOf(fn, other) && !state.heap.isStringValue(other)) {
                            const BVNodeId litC = ctx_.make_const(hashStringLiteral(*lit), 64);
                            const BVNodeId where = givenValueSite(fn, state, other, inlineDepth);
                            const BVNodeId hit = where != 0
                                ? ctx_.make_uf("looseeq:str", {where, litC}, 1)
                                : ctx_.make_uf("looseeq:str", {toBV64(getVal(state, other)), effKind(state, other), litC}, 1);
                            state.values[inst.result] = ctx_.make_ite(
                                isEq ? hit : ctx_.make_binary(BVOp::Xor, hit, one1_, 1), tVal, zero64_);
                            break;
                        }
                    }
                    if (inst.operands.size() == 2) {
                        const bool litL = stringLiteralOf(fn, inst.operands[0]) != nullptr;
                        const std::string* lit = stringLiteralOf(fn, inst.operands[litL ? 0 : 1]);
                        const il::ValueId other = inst.operands[litL ? 1 : 0];
                        if (lit && !stringLiteralOf(fn, other)) {
                            if (const BVNodeId where = givenValueSite(fn, state, other, inlineDepth); where != 0) {
                                const BVNodeId k = effKind(state, other);
                                BVNodeId hit = ctx_.make_binary(
                                    BVOp::And, ctx_.make_uf("isstr", {where}, 1),
                                    ctx_.make_binary(BVOp::Eq, ctx_.make_uf("strid", {where}, 64),
                                                     ctx_.make_const(hashStringLiteral(*lit), 64), 1), 1);
                                if (k != kindConst(kKindNumber)) {
                                    hit = ctx_.make_binary(BVOp::And, hit,
                                                           ctx_.make_binary(BVOp::Eq, k, kindConst(kKindNumber), 1), 1);
                                }
                                state.values[inst.result] = ctx_.make_ite(
                                    isEq ? hit : ctx_.make_binary(BVOp::Xor, hit, one1_, 1), tVal, zero64_);
                                break;
                            }
                        }
                    }
                    // Over kinds: undefined and null are equal to each
                    // other only under `==`, and `===` also tells a boolean
                    // from the number it is held as.
                    const BVNodeId k0 = effKind(state, inst.operands[0]), k1 = effKind(state, inst.operands[1]);
                    const BVNodeId n0 = nullishKind(k0), n1 = nullishKind(k1);
                    BVNodeId a = toBV64(getVal(state, inst.operands[0])), b = toBV64(getVal(state, inst.operands[1]));
                    const BVNodeId sameVal = ctx_.make_binary(floatMode_ ? BVOp::FEq : BVOp::Eq, a, b, 1);
                    // Kinds known here are folded, so a comparison of two
                    // numbers is the bare value test the solvers recognise.
                    auto constKind = [&](BVNodeId k) {
                        for (uint64_t c = 0; c < 4; ++c)
                            if (k == kindConst(c)) return static_cast<int>(c);
                        return -1;
                    };
                    const int c0 = constKind(k0), c1 = constKind(k1);
                    BVNodeId eq1;
                    if (c0 >= 0 && c1 >= 0) {
                        const bool nul0 = c0 >= static_cast<int>(kKindNullish), nul1 = c1 >= static_cast<int>(kKindNullish);
                        if (inst.op == Op::LooseEq) eq1 = (nul0 && nul1) ? one1_ : (nul0 || nul1) ? zero1_ : sameVal;
                        else eq1 = c0 != c1 ? zero1_ : nul0 ? one1_ : sameVal;
                    } else if (inst.op == Op::LooseEq) {
                        eq1 = ctx_.make_binary(BVOp::Or, ctx_.make_binary(BVOp::And, n0, n1, 1),
                                               ctx_.make_binary(BVOp::And, ctx_.make_binary(BVOp::Xor, ctx_.make_binary(BVOp::Or, n0, n1, 1), one1_, 1),
                                                                sameVal, 1), 1);
                    } else {
                        eq1 = ctx_.make_binary(BVOp::And, ctx_.make_binary(BVOp::Eq, k0, k1, 1),
                                               ctx_.make_binary(BVOp::Or, n0, sameVal, 1), 1);
                    }
                    if (eq1 == sameVal) {
                        const BVOp cmpOp = floatMode_ ? (isEq ? BVOp::FEq : BVOp::FNe) : (isEq ? BVOp::Eq : BVOp::Ne);
                        state.values[inst.result] = toBV64(ctx_.make_binary(cmpOp, a, b, 1));
                    } else {
                        state.values[inst.result] = ctx_.make_ite(isEq ? eq1 : ctx_.make_binary(BVOp::Xor, eq1, one1_, 1), tVal, zero64_);
                    }
                    state.heap.recordObjComparison(inst.result, inst.operands[0], inst.operands[1], isEq);
                    {
                        const std::string lp = state.heap.lookupObjPath(inst.operands[0]);
                        const std::string rp = state.heap.lookupObjPath(inst.operands[1]);
                        if (!lp.empty() && !rp.empty() && lp != rp) heapTable_.noteCompared(lp, rp);
                    }
                    break;
                }
                case Op::CmpLt: case Op::RelLt: case Op::CmpLe: case Op::RelLe:
                case Op::CmpGt: case Op::RelGt: case Op::CmpGe: case Op::RelGe: {
                    BVNodeId a = toBV64(getVal(state, inst.operands[0])), b = toBV64(getVal(state, inst.operands[1]));
                    bool swapOps = (inst.op == Op::CmpGt || inst.op == Op::RelGt || inst.op == Op::CmpGe || inst.op == Op::RelGe);
                    bool isLe = (inst.op == Op::CmpLe || inst.op == Op::RelLe || inst.op == Op::CmpGe || inst.op == Op::RelGe);
                    BVOp cmpOp = floatMode_ ? (isLe ? BVOp::FLe : BVOp::FLt) : (isLe ? BVOp::Sle : BVOp::Slt);
                    state.values[inst.result] = toBV64(ctx_.make_binary(cmpOp, swapOps ? b : a, swapOps ? a : b, 1));
                    break;
                }
                case Op::CreateArray: {
                    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
                    state.heap.evalPropSet(heapTable_, inst.result, "length",
                                           ctx_.make_const(static_cast<uint64_t>(std::max(0, inst.immI32)), 64));
                    state.arrayValues[inst.result] = {};
                    break;
                }
                case Op::ObjectLiteral:
                case Op::ArrayLiteral: {
                    const bool isArr = (inst.op == Op::ArrayLiteral);
                    state.values[inst.result] = state.heap.createLocalObject(heapTable_, inst.result);
                    std::vector<BVNodeId> elems;
                    if (isArr) {
                        elems.reserve(inst.operands.size());
                        state.heap.evalPropSet(heapTable_, inst.result, "length",
                                               ctx_.make_const(inst.operands.size(), 64));
                    }
                    for (size_t k = 0; k < inst.operands.size(); ++k) {
                        BVNodeId ev = toBV64(getVal(state, inst.operands[k]));
                        if (isArr) {
                            elems.push_back(ev);
                            state.heap.evalPropSet(heapTable_, inst.result, std::to_string(k), ev, inst.operands[k]);
                            storeKind(state, inst.result, std::to_string(k), inst.operands[k]);
                        } else if (inst.immI32 >= 0 && static_cast<size_t>(inst.immI32) < mod_.objectLiterals.size() &&
                                   k < mod_.objectLiterals[inst.immI32].keys.size() &&
                                   mod_.objectLiterals[inst.immI32].keys[k] < mod_.keyConstants.size()) {
                            const auto& kName = mod_.keyConstants[mod_.objectLiterals[inst.immI32].keys[k]];
                            state.heap.evalPropSet(heapTable_, inst.result, kName, ev, inst.operands[k]);
                            storeKind(state, inst.result, kName, inst.operands[k]);
                        }
                    }
                    if (isArr) state.arrayValues[inst.result] = std::move(elems);
                    break;
                }
                case Op::ArrayAppend: {
                    if (inst.operands.size() >= 2) {
                        BVNodeId elem = toBV64(getVal(state, inst.operands[1]));
                        auto& vec = state.arrayValues[inst.operands[0]];
                        state.heap.evalPropSet(heapTable_, inst.operands[0], std::to_string(vec.size()), elem, inst.operands[1]);
                        storeKind(state, inst.operands[0], std::to_string(vec.size()), inst.operands[1]);
                        vec.push_back(elem);
                        state.heap.evalPropSet(heapTable_, inst.operands[0], "length", ctx_.make_const(vec.size(), 64));
                    }
                    break;
                }
                case Op::ArraySpread:
                    evalArraySpreadOp(inst, state);
                    break;
                case Op::ElemGet: {
                    if (inst.operands.size() < 2) return {false, "malformed ElemGet", false, zero64_, {}, {}, zero1_};
                    if (std::string why = capturedReadRefusal(state, inst.operands[0]); !why.empty()) {
                        return {false, std::move(why), false, zero64_, {}, {}, zero1_};
                    }
                    BVNodeId idx = toBV64(getVal(state, inst.operands[1]));
                    if (state.heap.isStringValue(inst.operands[1])) {
                        BoundedSeq sSeq;
                        loadBoundedSeq(state, inst.operands[1], /*asString=*/true, sSeq);
                        idx = packBoundedStringNode(ctx_, sSeq.len, sSeq.elems);
                    }
                    if (const std::string eb = state.heap.lookupObjPath(inst.operands[0]); !eb.empty()) {
                        // The element's kind, where the function stored a
                        // boolean, undefined or null in one.
                        const std::string pre = state.heap.resolveObjPath(eb) + ".";
                        if (idx < ctx_.nodes().size() && ctx_.nodes()[idx].op == BVOp::Const) {
                            loadKind(state, inst.operands[0], std::to_string(static_cast<int64_t>(ctx_.nodes()[idx].imm)),
                                     inst.result);
                        } else {
                            BVNodeId k = kindConst(kKindNumber);
                            for (auto it = state.heap.writeKinds.lower_bound(pre);
                                 it != state.heap.writeKinds.end() && it->first.compare(0, pre.size(), pre) == 0; ++it) {
                                const std::string rest = it->first.substr(pre.size());
                                if (rest.empty() || rest.find_first_not_of("0123456789") != std::string::npos) {
                                    if (rest.rfind("[@", 0) == 0) {
                                        return {false, "an element of unknown index that may be a boolean or null",
                                                false, zero64_, {}, {}, zero1_, zero1_};
                                    }
                                    continue;
                                }
                                k = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, ctx_.make_const(std::stoull(rest), 64), 1),
                                                  it->second, k);
                            }
                            // Each entry is its element's kind now: an element
                            // written at an unknown index, then a known one.
                            k = symbolicKindsAt(state, state.heap.resolveObjPath(eb), idx, k);
                            for (auto it = state.heap.writeKinds.lower_bound(pre);
                                 it != state.heap.writeKinds.end() && it->first.compare(0, pre.size(), pre) == 0; ++it) {
                                const std::string rest = it->first.substr(pre.size());
                                if (rest.empty() || rest.find_first_not_of("0123456789") != std::string::npos) continue;
                                k = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, ctx_.make_const(std::stoull(rest), 64), 1),
                                                  it->second, k);
                            }
                            setKind(state, inst.result, k);
                        }
                    }
                    auto arrIt = state.arrayValues.find(inst.operands[0]);
                    if (arrIt != state.arrayValues.end() && !arrIt->second.empty()) {
                        const auto& elems = arrIt->second;
                        if (idx < ctx_.nodes().size() && ctx_.nodes()[idx].op == BVOp::Const) {
                            int64_t cIdx = static_cast<int64_t>(ctx_.nodes()[idx].imm);
                            BVNodeId ev = (cIdx >= 0 && static_cast<size_t>(cIdx) < elems.size())
                                              ? elems[static_cast<size_t>(cIdx)] : zero64_;
                            state.values[inst.result] = ev;
                            if (cIdx < 0 || static_cast<size_t>(cIdx) >= elems.size()) state.undefValues.insert(inst.result);
                            if (ev < ctx_.nodes().size() && ctx_.nodes()[ev].op == BVOp::Const &&
                                (ctx_.nodes()[ev].imm >> 48) == 0x00F0u) {
                                state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[ev].imm & 0xFFFFFFFFu);
                                state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[ev].imm >> 32) & 0xFFFFu);
                            }
                            break;
                        }
                        BVNodeId res = zero64_;
                        for (size_t i = 0; i < elems.size(); ++i) {
                            res = ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idx, ctx_.make_const(i, 64)), elems[i], res);
                        }
                        state.values[inst.result] = res;
                        break;
                    }
                    BVNodeId elemVal = zero64_;
                    bool isUndefElem = false;
                    if (!state.heap.evalElemGet(heapTable_, inst.operands[0], idx, inst.result, elemVal, &isUndefElem)) {
                        return {false, "unsupported dynamic array ElemGet", false, zero64_, {}, {}, zero1_};
                    }
                    if (isUndefElem) state.undefValues.insert(inst.result);
                    if (elemVal < ctx_.nodes().size() && ctx_.nodes()[elemVal].op == BVOp::Const &&
                        (ctx_.nodes()[elemVal].imm >> 48) == 0x00F0u) {
                        state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[elemVal].imm & 0xFFFFFFFFu);
                        state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[elemVal].imm >> 32) & 0xFFFFu);
                    }
                    state.values[inst.result] = elemVal;
                    break;
                }
                case Op::ElemSet: {
                    if (inst.operands.size() < 3) return {false, "malformed ElemSet", false, zero64_, {}, {}, zero1_};
                    if (isCapturedPath(state, state.heap.lookupObjPath(inst.operands[0]))) {
                        return {false, "an element of an object a variable of the function that made this one holds is set",
                                false, zero64_, {}, {}, zero1_};
                    }
                    BVNodeId idxNode = toBV64(getVal(state, inst.operands[1]));
                    BVNodeId valNode = toBV64(getVal(state, inst.operands[2]));
                    auto arrIt = state.arrayValues.find(inst.operands[0]);
                    if (arrIt != state.arrayValues.end() && idxNode < ctx_.nodes().size() &&
                        ctx_.nodes()[idxNode].op == BVOp::Const) {
                        int64_t cIdx = static_cast<int64_t>(ctx_.nodes()[idxNode].imm);
                        if (cIdx >= 0 && cIdx < 512) {
                            if (static_cast<size_t>(cIdx) >= arrIt->second.size()) {
                                arrIt->second.resize(static_cast<size_t>(cIdx) + 1, zero64_);
                            }
                            arrIt->second[static_cast<size_t>(cIdx)] = valNode;
                        }
                    } else if (arrIt != state.arrayValues.end()) {
                        if (arrIt->second.size() <= 64) {
                            for (size_t k = 0; k < arrIt->second.size(); ++k) {
                                BVNodeId eqK = ctx_.make_binary(BVOp::Eq, idxNode, ctx_.make_const(k, 64), 1);
                                arrIt->second[k] = ctx_.make_ite(eqK, valNode, arrIt->second[k]);
                            }
                        } else {
                            state.arrayValues.erase(arrIt);
                        }
                    }
                    if (!state.heap.evalElemSet(heapTable_, inst.operands[0], idxNode, valNode, inst.operands[2])) {
                        if (auto g = state.globalRefs.find(inst.operands[0]);
                            g != state.globalRefs.end() &&
                            setOutside(inst, g->second, "[]", {inst.operands[1], inst.operands[2]}, state)) {
                            break;
                        }
                        if (inModuleInit_) {
                            initSkipped(state, "unsupported ElemSet on non-tracked receiver");
                            break;
                        }
                        return {false, "unsupported ElemSet on non-tracked receiver", false, zero64_, {}, {}, zero1_};
                    }
                    if (idxNode < ctx_.nodes().size() && ctx_.nodes()[idxNode].op == BVOp::Const) {
                        storeKind(state, inst.operands[0], std::to_string(static_cast<int64_t>(ctx_.nodes()[idxNode].imm)),
                                  inst.operands[2]);
                    } else if (const std::string eb = state.heap.lookupObjPath(inst.operands[0]); !eb.empty()) {
                        // Its kind, over every element written before that it
                        // may be (each entry's kind is its element's now, as
                        // its value is: SymbolicHeapState::evalElemSet).
                        const BVNodeId vk = effKind(state, inst.operands[2]);
                        const std::string rb = state.heap.resolveObjPath(eb);
                        for (const auto& [wPath, wVal] : state.heap.writes) {
                            const BVNodeId at = state.heap.elementKeyNode(heapTable_, rb, wPath);
                            if (at == 0 || at == idxNode) continue;
                            const BVNodeId was = state.heap.kindAt(heapTable_, wPath);
                            if (was == vk) continue;
                            state.heap.writeKinds[wPath] =
                                ctx_.make_ite(ctx_.make_binary(BVOp::Eq, idxNode, at, 1), vk, was);
                        }
                        const std::string symKey = eb + "[@" + std::to_string(idxNode) + "]";
                        if (vk == kindConst(kKindNumber) && !hasSymbolicKinds(state, rb)) state.heap.writeKinds.erase(symKey);
                        else state.heap.writeKinds[symKey] = vk;
                    }
                    if (inst.result != il::kNoValue) state.values[inst.result] = valNode;
                    break;
                }
                case Op::GlobalGet:
                case Op::ResolveName: {
                    SymEvalOutcome sub = evalGlobalGetOp(inst, state);
                    if (!sub.supported) return sub;
                    break;
                }
                case Op::Construct: {
                    auto sub = evalConstructOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) return sub;
                    break;
                }
                case Op::SuperCall: {
                    il::ValueId thisParamId = static_cast<il::ValueId>(fn.needsEnv ? 1 : 0);
                    state.heap.propagateAlias(thisParamId, inst.result);
                    state.values[inst.result] = toBV64(getVal(state, thisParamId));
                    if (inst.operands.size() >= 3) {
                        state.heap.evalPropSet(heapTable_, thisParamId, "length", toBV64(getVal(state, inst.operands[2])), inst.operands[2]);
                    }
                    break;
                }
                case Op::MethodCall: {
                    auto sub = evalMethodCallOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) return sub;
                    break;
                }
                case Op::MethodCallSpread: {
                    auto sub = evalCallSpreadOp(inst, true, state);
                    if (!sub.supported || sub.hasReturn) return sub;
                    break;
                }
                case Op::DynamicCall: {
                    auto sub = evalDynamicCallOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) return sub;
                    break;
                }
                case Op::DynamicCallSpread: {
                    auto sub = evalCallSpreadOp(inst, false, state);
                    if (!sub.supported || sub.hasReturn) return sub;
                    break;
                }
                case Op::Call: {
                    auto sub = evalDirectCallOp(inst, inlineDepth, state);
                    if (!sub.supported || sub.hasReturn) return sub;
                    break;
                }
                case Op::EnvCreate: {
                    uint32_t parentId = (!inst.operands.empty() && state.envIds.count(inst.operands[0]))
                                            ? state.envIds[inst.operands[0]] : 0;
                    // Env 0 is the module's: the scope the entry makes, not
                    // one a function it runs makes (an IIFE's would read as
                    // the module's, slot for slot).
                    uint32_t newId = (inModuleInit_ && state.nextEnvId == 1 && fn.isEntryPoint && inlineDepth == 0)
                                         ? 0 : state.nextEnvId++;
                    if (newId != 0) state.envParent[newId] = parentId;
                    state.envIds[inst.result] = newId;
                    if (newId != 0 || inModuleInit_) {   // (0: the module's, init's)
                        if (fnIndex_.empty()) {
                            for (uint32_t i = 0; i < mod_.functions.size(); ++i) fnIndex_[&mod_.functions[i]] = i;
                        }
                        if (auto fi = fnIndex_.find(&fn); fi != fnIndex_.end()) {
                            state.envOrigin[newId] = {fi->second, inst.result};
                        }
                    }
                    if (!inModuleInit_) {
                        // A fresh scope: nothing of one a callee numbered alike.
                        const std::string pre = envPath(static_cast<uint64_t>(newId) << 32);
                        const std::string scope = pre.substr(0, pre.rfind('.') + 1);
                        for (auto* m : {&state.heap.writes, &state.heap.writeKinds}) {
                            for (auto it = m->lower_bound(scope); it != m->end() && it->first.rfind(scope, 0) == 0;) {
                                it = m->erase(it);
                            }
                        }
                        for (auto it = state.envKinds.begin(); it != state.envKinds.end();) {
                            it = (static_cast<uint32_t>(it->first >> 32) == newId) ? state.envKinds.erase(it) : std::next(it);
                        }
                    }
                    state.values[inst.result] = zero64_;
                    break;
                }
                case Op::ModuleEnvSet:
                    if (!inst.operands.empty()) state.envIds[inst.operands[0]] = 0;
                    break;
                case Op::ModuleEnvGet:
                    state.envIds[inst.result] = 0;
                    state.values[inst.result] = zero64_;
                    break;
                case Op::EnvSet: {
                    if (inst.operands.size() >= 2) {
                        uint64_t key = resolveEnvSlotKey(state, inst.operands[0], inst.envDepth, inst.envIndex);
                        if (foreignEnvs_.count(static_cast<uint32_t>(key >> 32))) {
                            // Which binding a slot of a scope not this run's is
                            // in the other version is not known.
                            return {false, "a variable of the function that made this one is set", false, zero64_,
                                    {}, {}, zero1_, zero1_};
                        }
                        il::ValueId valId = inst.operands[1];
                        state.envSlots[key] = toBV64(getVal(state, valId));
                        state.heap.propagateEnvSet(key, valId);
                        if (state.arrayValues.count(valId)) state.envArrays[key] = state.arrayValues[valId];
                        if (state.funcRefs.count(valId)) state.envFuncRefs[key] = state.funcRefs[valId];
                        if (state.funcEnvs.count(valId)) state.envFuncEnvs[key] = state.funcEnvs[valId];
                        if (state.globalRefs.count(valId)) state.envGlobalRefs[key] = state.globalRefs[valId];
                        if (state.undefValues.count(valId)) state.envUndef.insert(key);
                        else state.envUndef.erase(key);
                        const BVNodeId k = effKind(state, valId);
                        if (k == kindConst(kKindNumber)) state.envKinds.erase(key);
                        else state.envKinds[key] = k;
                        if (!inModuleInit_) {
                            // Kept in the heap too: a caller reads what its
                            // callee wrote, and what outlives the call is
                            // compared.
                            if (inlineDepth > 0 && static_cast<uint32_t>(key >> 32) < state.envFloor &&
                                (state.funcRefs.count(valId) || state.arrayValues.count(valId) ||
                                 state.globalRefs.count(valId))) {
                                return {false, "a function called stores a function or an array in its caller's variable",
                                        false, zero64_, {}, {}, zero1_, zero1_};
                            }
                            const std::string p = envPath(key);
                            state.heap.writes[p] = state.envSlots[key];
                            if (k == kindConst(kKindNumber)) state.heap.writeKinds.erase(p);
                            else state.heap.writeKinds[p] = k;
                        }
                    }
                    break;
                }
                case Op::EnvGet:
                case Op::EnvGetTdz: {
                    uint64_t key = resolveEnvSlotKey(state, inst.operands.empty() ? 0 : inst.operands[0],
                                                     inst.envDepth, inst.envIndex);
                    // A variable of the module that its init, not followed to
                    // its end, did not reach: what it holds is not known (not 0).
                    // (Nor one of a scope from outside this run: init may have
                    // made it, an IIFE's.)
                    if (moduleInitPartial_ && !inModuleInit_ &&
                        ((key >> 32) == 0 || (initStoppedShort_ && foreignEnvs_.count(static_cast<uint32_t>(key >> 32)))) &&
                        !state.envSlots.count(key) &&
                        !state.envFuncRefs.count(key) && !state.envGlobalRefs.count(key) &&
                        !state.envArrays.count(key) && !state.envUndef.count(key) &&
                        !state.heap.writes.count(envPath(key))) {
                        return {false,
                                "a variable of the module that its init (not followed to its end" +
                                    (moduleInitStop_.empty() ? std::string() : ": " + moduleInitStop_) + ") did not reach",
                                false, zero64_, {}, {}, zero1_, zero1_};
                    }
                    if (foreignEnvs_.count(static_cast<uint32_t>(key >> 32)) && !state.envSlots.count(key) &&
                        !state.envFuncRefs.count(key) && !state.envGlobalRefs.count(key) &&
                        !state.envArrays.count(key) && !state.heap.writes.count(envPath(key)) &&
                        !state.envUndef.count(key)) {
                        // A function its maker keeps in a variable set once
                        // (`const f = () => ...`), read where it is set.
                        const uint32_t envId = static_cast<uint32_t>(key >> 32);
                        auto sc = foreignScope_.find(envId);
                        if (sc != foreignScope_.end()) {
                            auto sf = slotFunctions_.find({sc->second.first, sc->second.second, inst.envIndex});
                            // Read where the maker has set it: an env.get.tdz
                            // only in a function made after the set.
                            bool set = sf != slotFunctions_.end();
                            if (set && inst.op == Op::EnvGetTdz) {
                                uint32_t self = UINT32_MAX;
                                for (size_t fi = 0; fi < mod_.functions.size(); ++fi) {
                                    if (&mod_.functions[fi] == &fn) self = static_cast<uint32_t>(fi);
                                }
                                const uint32_t a = self == UINT32_MAX ? UINT32_MAX : ancestorMadeBy(self, sc->second.first);
                                set = a != UINT32_MAX && madeAfterSet(sc->second.first, a, sf->second);
                            }
                            if (set) {
                                uint32_t madeIn = UINT32_MAX;
                                if (sf->second.fn < mod_.functions.size() && !mod_.functions[sf->second.fn].needsEnv) {
                                    madeIn = 0;   // it reads no scope
                                }
                                for (const auto& [id, at] : foreignScope_) {
                                    if (at == std::make_pair(sc->second.first, sf->second.madeIn)) madeIn = id;
                                }
                                if (madeIn != UINT32_MAX) {
                                    const uint32_t k = sf->second.fn;
                                    state.funcRefs[inst.result] = k;
                                    state.funcEnvs[inst.result] = madeIn;
                                    state.heap.objPaths[inst.result] = "__fn_" + std::to_string(k);
                                    state.values[inst.result] = ctx_.make_const(
                                        0x00F0000000000000ULL | (static_cast<uint64_t>(madeIn & 0xFFFFu) << 32) | k, 64);
                                    break;
                                }
                            }
                        }
                        // Else it is an input, as a parameter is: the binding
                        // of its name that many scopes out, the same in both
                        // versions (a pair of closures is compared for every
                        // value of what they share with their maker).
                        auto fd = foreignDepth_.find(envId);
                        const std::string name =
                            inst.keyIndex < mod_.keyConstants.size() ? mod_.keyConstants[inst.keyIndex] : std::string();
                        if (fd == foreignDepth_.end() || fd->second == UINT32_MAX || name.empty()) {
                            return {false, "a variable of the function that made this one is not modelled", false,
                                    zero64_, {}, {}, zero1_, zero1_};
                        }
                        const BVNodeId site = ctx_.make_const(
                            hashStringLiteral("captured:" + std::to_string(fd->second) + ":" + name), 64);
                        if (inst.op == Op::EnvGetTdz) {   // read in its dead zone: it throws
                            noteThrow(state, ctx_.make_uf("throws:captured", {site}, 1), state.heap);
                        }
                        // After a call outside ran a function that may set it,
                        // it is what that left (another input).
                        // (One set once, by its maker, holds what it did.)
                        bool fixed = false;
                        if (auto fs = foreignScope_.find(envId); fs != foreignScope_.end()) {
                            fixed = slotsSetOnceByMaker_.count(
                                        {fs->second.first, fs->second.second, static_cast<uint32_t>(key & 0xFFFFFFFFu)}) > 0;
                        }
                        const BVNodeId epoch = (capturedEpoch_ != 0 && !fixed) ? capturedEpoch_ : zero64_;
                        state.values[inst.result] = ctx_.make_uf("captured", {site, epoch}, 64);
                        // Where it came from: that read (of that binding then).
                        capturedSite_[state.values[inst.result]] = state.values[inst.result];
                        state.valueKind[inst.result] = ctx_.make_uf("kind:captured", {site, epoch}, kKindWidth);
                        // Used as an object, it is one of its own, read as a
                        // parameter's (its fields are not set here: below).
                        state.heap.objPaths[inst.result] =
                            "__cap_" + std::to_string(fd->second) + "_" + name +
                            (epoch != zero64_ ? "_e" + std::to_string(epoch) : std::string());
                        state.undefValues.erase(inst.result);
                        break;
                    }
                    if (!foreignEnvs_.count(static_cast<uint32_t>(key >> 32)) &&
                        !state.envSlots.count(key) && !state.envFuncRefs.count(key) &&
                        !state.envGlobalRefs.count(key) && !state.envArrays.count(key)) {
                        for (uint32_t eid = 0; eid < state.nextEnvId; ++eid) {
                            uint64_t alt = (static_cast<uint64_t>(eid) << 32) | inst.envIndex;
                            if (state.envSlots.count(alt) || state.envFuncRefs.count(alt) ||
                                state.envGlobalRefs.count(alt) || state.envArrays.count(alt)) {
                                key = alt;
                                break;
                            }
                        }
                    }
                    auto it = state.envSlots.find(key);
                    BVNodeId ev = (it != state.envSlots.end()) ? it->second : zero64_;
                    if (!inModuleInit_) heapTable_.noteInitRead(envPath(key));
                    if (auto kIt = state.envKinds.find(key); kIt != state.envKinds.end()) setKind(state, inst.result, kIt->second);
                    bool fromHeap = false;
                    if (!inModuleInit_) {
                        // What a callee (or a branch) left there, with its kind.
                        const std::string p = envPath(key);
                        if (auto hIt = state.heap.writes.find(p); hIt != state.heap.writes.end()) {
                            ev = hIt->second;
                            setKind(state, inst.result, state.heap.kindAt(heapTable_, p));
                            fromHeap = true;
                        }
                    }
                    state.values[inst.result] = ev;
                    state.heap.propagateEnvGet(key, inst.result);
                    if (state.envArrays.count(key)) state.arrayValues[inst.result] = state.envArrays[key];
                    if (state.envFuncRefs.count(key)) state.funcRefs[inst.result] = state.envFuncRefs[key];
                    if (state.envFuncEnvs.count(key)) state.funcEnvs[inst.result] = state.envFuncEnvs[key];
                    if (state.envGlobalRefs.count(key)) state.globalRefs[inst.result] = state.envGlobalRefs[key];
                    if (state.envUndef.count(key) && !fromHeap) state.undefValues.insert(inst.result);
                    if (std::string gotPath = state.heap.lookupObjPath(inst.result); !gotPath.empty()) {
                        for (const auto& [cv, cIdx] : state.ctorOf) {
                            if (state.heap.lookupObjPath(cv) == gotPath) {
                                state.ctorOf[inst.result] = cIdx;
                                break;
                            }
                        }
                    }
                    if (ev < ctx_.nodes().size() && ctx_.nodes()[ev].op == BVOp::Const &&
                        (ctx_.nodes()[ev].imm >> 48) == 0x00F0u) {
                        state.funcRefs[inst.result] = static_cast<uint32_t>(ctx_.nodes()[ev].imm & 0xFFFFFFFFu);
                        state.funcEnvs[inst.result] = static_cast<uint32_t>((ctx_.nodes()[ev].imm >> 32) & 0xFFFFu);
                    }
                    break;
                }
                case Op::Throw:
                    if (inlineDepth == 0 && !inModuleInit_) exposeClosureScopes(state, 0, 0);
                    return {true, {}, true, zero64_, leftHeap(state), {}, one1_, zero1_};
                case Op::Jump:
                    if (!checkBackedgeLimit(blockId, inst.target.block, state)) {
                        return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                    }
                    applyEdgeArgsInPlace(fn, inst.target, state);
                    blockId = inst.target.block;
                    ++steps;
                    jumpedInPlace = true;
                    break;
                case Op::Branch: {
                    BVNodeId condNode = toBool1(toBV64(getVal(state, inst.operands[0])));
                    int folded = tryFoldRefinedBranchCond(ctx_, condNode, heapTable_.domainMin(),
                                                          heapTable_.domainMax(), state.heap.refinedIntervals);
                    if (folded >= 0) {
                        const il::BlockTarget& edge = (folded != 0) ? inst.target : inst.elseTarget;
                        if (!checkBackedgeLimit(blockId, edge.block, state)) {
                            return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                        }
                        applyEdgeArgsInPlace(fn, edge, state);
                        blockId = edge.block;
                        ++steps;
                        jumpedInPlace = true;
                        break;
                    }
                    if (blockId < blockInCycle.size() && blockInCycle[blockId]) {
                        state.symbolicLoopActive = true;
                    }
                    if (inModuleInit_) {
                        // A loop init goes round again on a test it cannot
                        // decide: each time round forks, with no end it knows.
                        bool again = false;
                        for (const auto& [h, cnt] : state.loopHeaderVisits) again = again || cnt >= 2;
                        // Nor one on what it guessed: either way is a guess,
                        // and following both costs what it cannot pay back.
                        if (!again && initGuesses_ > 0) {
                            again = coneHasUf(ctx_, condNode, initTag_ + "guess") ||
                                    coneHasUf(ctx_, condNode, initTag_ + "guesskind");
                        }
                        if (again) {
                            moduleInitPartial_ = true;
                            if (moduleInitStop_.empty()) moduleInitStop_ = "a loop on a test it cannot decide";
                            initHalted_ = true;
                            saveModuleInitSnapshot(state);
                            return {true, {}, true, zero64_, std::move(state.heap), {}, zero1_, zero1_};
                        }
                    }
                    il::BlockId mergedJoin = il::kNoBlock;
                    if (tryMergeLocalDiamond(fn, blockId, inst, condNode, steps, inlineDepth, state, mergedJoin)) {
                        blockId = mergedJoin;
                        ++steps;
                        jumpedInPlace = true;
                        break;
                    }
                    SymState trueState = state;
                    if (trackUndefUse_) {
                        trueState.pathCond = conj(state.pathCond, condNode);
                        state.pathCond = conj(state.pathCond, ctx_.make_binary(BVOp::Xor, condNode, one1_, 1));
                    }
                    trueState.heap.unifyBranchAlias(heapTable_, inst.operands[0], condNode, true);
                    applyEdgeArgsInPlace(fn, inst.target, trueState);
                    SymEvalOutcome trueOut;
                    if (!checkBackedgeLimit(blockId, inst.target.block, trueState)) {
                        trueOut = {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                    } else {
                        trueOut = evalBlockPath(fn, inst.target.block, std::move(trueState), steps + 1, inlineDepth);
                    }
                    if (!trueOut.supported) return trueOut;

                    state.heap.unifyBranchAlias(heapTable_, inst.operands[0], condNode, false);
                    applyEdgeArgsInPlace(fn, inst.elseTarget, state);
                    SymEvalOutcome falseOut;
                    if (!checkBackedgeLimit(blockId, inst.elseTarget.block, state)) {
                        falseOut = {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                    } else {
                        falseOut = evalBlockPath(fn, inst.elseTarget.block, std::move(state), steps + 1, inlineDepth);
                    }
                    if (!falseOut.supported) return falseOut;

                    BVNodeId tExc = (trueOut.exceededBoundNode != 0) ? trueOut.exceededBoundNode : zero1_;
                    BVNodeId fExc = (falseOut.exceededBoundNode != 0) ? falseOut.exceededBoundNode : zero1_;
                    if (trueOut.hasReturn && falseOut.hasReturn) {
                        BVNodeId tThrew = (trueOut.threwNode != 0) ? trueOut.threwNode : zero1_;
                        BVNodeId fThrew = (falseOut.threwNode != 0) ? falseOut.threwNode : zero1_;
                        BVNodeId merged = (tThrew == one1_ && fThrew != one1_) ? falseOut.returnVal
                                        : (fThrew == one1_ && tThrew != one1_) ? trueOut.returnVal
                                        : ctx_.make_ite(condNode, trueOut.returnVal, falseOut.returnVal);
                        BVNodeId mergedThrew = (tThrew == fThrew) ? tThrew : ctx_.make_ite(condNode, tThrew, fThrew);
                        BVNodeId mergedExc = (tExc == fExc) ? tExc : ctx_.make_ite(condNode, tExc, fExc);
                        SymbolicHeapState mergedHeap = SymbolicHeapState::mergeBranches(
                            heapTable_, condNode, trueOut.finalHeap, falseOut.finalHeap,
                            trueOut.returnVal, tThrew, falseOut.returnVal, fThrew, merged);
                        std::string retObj = (trueOut.returnObjPath == falseOut.returnObjPath) ? trueOut.returnObjPath
                                           : (tThrew == one1_ && fThrew != one1_) ? falseOut.returnObjPath
                                           : (fThrew == one1_ && tThrew != one1_) ? trueOut.returnObjPath : std::string{};
                        uint32_t retCtor = (trueOut.returnCtorOf == falseOut.returnCtorOf) ? trueOut.returnCtorOf
                                         : (tThrew == one1_ && fThrew != one1_) ? falseOut.returnCtorOf
                                         : (fThrew == one1_ && tThrew != one1_) ? trueOut.returnCtorOf : UINT32_MAX;
                        BVNodeId tKind = returnKindOf(trueOut);
                        BVNodeId fKind = returnKindOf(falseOut);
                        BVNodeId mergedKind = (tThrew == one1_ && fThrew != one1_) ? fKind
                                            : (fThrew == one1_ && tThrew != one1_) ? tKind
                                            : mergeKinds(condNode, tKind, fKind);
                        return {true, {}, true, merged, std::move(mergedHeap), std::move(retObj), mergedThrew, mergedExc,
                                UINT32_MAX, 0, retCtor, {}, {}, mergedKind};
                    }
                    if (trueOut.hasReturn) {
                        trueOut.exceededBoundNode = ctx_.make_binary(BVOp::Or, ctx_.make_unary(BVOp::Not, condNode), tExc);
                        return trueOut;
                    }
                    if (falseOut.hasReturn) {
                        falseOut.exceededBoundNode = ctx_.make_binary(BVOp::Or, condNode, fExc);
                        return falseOut;
                    }
                    return {true, "loop unroll bound reached", false, zero64_, {}, {}, zero1_, one1_};
                }
                case Op::Ret: {
                    if (inModuleInit_) saveModuleInitSnapshot(state);
                    BVNodeId ret = inst.operands.empty() ? zero64_ : toBV64(getVal(state, inst.operands[0]));
                    std::string retPath = inst.operands.empty() ? std::string{} : state.heap.lookupObjPath(inst.operands[0]);
                    uint32_t retFnRef = (!inst.operands.empty() && state.funcRefs.count(inst.operands[0]))
                                            ? state.funcRefs[inst.operands[0]] : UINT32_MAX;
                    uint32_t retFnEnv = (!inst.operands.empty() && state.funcEnvs.count(inst.operands[0]))
                                            ? state.funcEnvs[inst.operands[0]] : 0;
                    uint32_t retCtor = (!inst.operands.empty() && state.ctorOf.count(inst.operands[0]))
                                           ? state.ctorOf[inst.operands[0]] : UINT32_MAX;
                    std::string retGlob = (!inst.operands.empty() && state.globalRefs.count(inst.operands[0]))
                                              ? state.globalRefs[inst.operands[0]] : std::string{};
                    std::vector<BVNodeId> retArr = (!inst.operands.empty() && state.arrayValues.count(inst.operands[0]))
                                                       ? state.arrayValues[inst.operands[0]] : std::vector<BVNodeId>{};
                    if (inlineDepth == 0 && !inModuleInit_ && !inst.operands.empty()) {
                        canonicalizeSeqReturn(inst.operands[0], state, retPath, ret);
                    }
                    if (inlineDepth == 0 && !inModuleInit_) exposeClosureScopes(state, ret, retFnEnv);
                    BVNodeId pathThrew = (state.threwCond != 0) ? state.threwCond : zero1_;
                    BVNodeId pathExc = (state.exceededCond != 0) ? state.exceededCond : zero1_;
                    BVNodeId retKind = inst.operands.empty() ? kindConst(kKindNullish) : effKind(state, inst.operands[0]);
                    if (ret < ctx_.nodes().size() && ctx_.nodes()[ret].op == BVOp::UF && isOpaqueResult(ret)) {
                        // A call's result read back from where it was stored keeps its type.
                        const std::string sym(ctx_.uf_symbol_name(ctx_.nodes()[ret].imm));
                        const std::vector<BVNodeId> args = ctx_.uf_args(ret);
                        retKind = ctx_.make_uf("kind:" + sym.substr(7), args, kKindWidth);
                    }
                    return {true, {}, true, ret, leftHeap(state), std::move(retPath), pathThrew, pathExc,
                            retFnRef, retFnEnv, retCtor, std::move(retGlob), std::move(retArr), retKind};
                }
                default:
                    if (inModuleInit_ && inst.op == Op::AccessorDef && !inst.operands.empty() &&
                        inst.keyIndex < mod_.keyConstants.size()) {
                        // A getter or setter of a class (or literal): that
                        // name of the object, as an accessor defineProperty
                        // makes (a function reading it on `this` follows its
                        // class's getter).
                        std::string target = state.heap.lookupObjPath(inst.operands[0]);
                        if (!target.empty()) target = state.heap.resolveObjPath(target);
                        if (!target.empty() && target.find('[') == std::string::npos) {
                            const std::string& name = mod_.keyConstants[inst.keyIndex];
                            initChangedNames_[target].insert(name);
                            const std::string at = target + ".__init_def" + std::to_string(initDefs_[target]++);
                            state.heap.writes[at + ".name"] = ctx_.make_const(hashStringLiteral(name), 64);
                            if (inst.operands.size() >= 2) state.heap.writes[at + ".get"] = toBV64(getVal(state, inst.operands[1]));
                            if (inst.operands.size() >= 3) state.heap.writes[at + ".set"] = toBV64(getVal(state, inst.operands[2]));
                            break;
                        }
                    }
                    if (inst.op == Op::PatternCheck && inst.operands.size() == 1 && inst.result != il::kNoValue) {
                        // A destructuring's source (bronze_pattern_check):
                        // itself, or a TypeError where it is undefined or null.
                        const il::ValueId src = inst.operands[0];
                        noteThrow(state, nullishKind(effKind(state, src)), state.heap);
                        state.values[inst.result] = toBV64(getVal(state, src));
                        state.heap.propagateAlias(src, inst.result);
                        if (state.arrayValues.count(src)) state.arrayValues[inst.result] = state.arrayValues[src];
                        if (state.globalRefs.count(src)) state.globalRefs[inst.result] = state.globalRefs[src];
                        if (state.undefValues.count(src)) state.undefValues.insert(inst.result);
                        if (state.heap.isStringValue(src) || state.hashedStrings.count(src))
                            state.hashedStrings.insert(inst.result);
                        setKind(state, inst.result, kindOf(state, src));
                        break;
                    }
                    if (!inModuleInit_ && (inst.op == Op::IterOpen || inst.op == Op::IterStep ||
                                           inst.op == Op::IterValue || inst.op == Op::IterClose)) {
                        // The iterator protocol (GetIterator, IteratorStep,
                        // its value, IteratorClose): each a call outside given
                        // its operands, in order, as `r[k]` on a value from
                        // outside is. What an iterator does (an array's, a
                        // generator, a Symbol.iterator a program defined) is
                        // not followed, so both versions are taken to see the
                        // same iteration of the same source; a counterexample
                        // from it is checked by running both, which does not
                        // follow iteration either, so it stays unknown.
                        const std::string opKey = il::opName(inst.op);
                        SymState probe = state;
                        const SymEvalOutcome out =
                            evalOpaqueCall(inst, "(" + opKey + ")", opKey, il::kNoValue, inst.operands, probe,
                                           "unsupported IL operation: " + opKey, false, true);
                        if (out.supported) {
                            state = std::move(probe);
                            break;
                        }
                    }
                    if (inModuleInit_) {
                        initSkipped(state, std::string("unsupported IL operation: ") + il::opName(inst.op));
                        initGuessInto(state, inst.result);
                        break;
                    }
                    return {false, std::string("unsupported IL operation: ") + il::opName(inst.op), false, zero64_, {}, {}, zero1_, zero1_};
            }
            if (inst.result != il::kNoValue && inst.type == il::Type::Bool) setKind(state, inst.result, kindConst(kKindBool));
            if (jumpedInPlace) break;
        }
        if (!jumpedInPlace) {
            return {false, "block terminated without Ret/Jump/Branch", false, zero64_, {}, {}, zero1_, zero1_};
        }
    }
}

const std::string* SymbolicIlBuilder::stringLiteralOf(const il::Function& fn, il::ValueId v) const {
    for (const auto& b : fn.blocks) {
        for (const auto& i : b.instructions) {
            if (i.result != v) continue;
            if (i.op == il::Op::Box && i.operands.empty() && i.keyIndex < mod_.keyConstants.size()) {
                return &mod_.keyConstants[i.keyIndex];
            }
            return nullptr;
        }
    }
    return nullptr;
}

bool SymbolicIlBuilder::typeofOnlyCompared(const il::Function& fn, il::ValueId v) const {
    using Op = il::Op;
    bool any = false;
    for (const auto& b : fn.blocks) {
        for (const auto& i : b.instructions) {
            for (il::ValueId u : i.target.args) if (u == v) return false;
            for (il::ValueId u : i.elseTarget.args) if (u == v) return false;
            bool uses = false;
            for (il::ValueId u : i.operands) uses = uses || u == v;
            if (!uses) continue;
            any = true;
            if (i.op == Op::StringInternProbe) {
                if (!typeofOnlyCompared(fn, i.result)) return false;
                continue;
            }
            const bool eq = i.op == Op::CmpEq || i.op == Op::StrictEq || i.op == Op::LooseEq || i.op == Op::CmpNe;
            if (!eq || i.operands.size() != 2) return false;
            const il::ValueId other = i.operands[0] == v ? i.operands[1] : i.operands[0];
            if (!stringLiteralOf(fn, other)) return false;
        }
    }
    return any;
}

BVNodeId SymbolicIlBuilder::givenValueSite(const il::Function& fn, const SymState& state, il::ValueId v,
                                           uint32_t inlineDepth) {
    // What evalTypeOfInst takes for a value given to the function: one with a
    // path that is not the function's own object, an array, a string, a
    // function or a call outside's result. Its site is that path.
    if (state.heap.isStringValue(v) || state.funcRefs.count(v) || state.arrayValues.count(v) ||
        state.globalRefs.count(v) || v == state.receiverId) {
        return 0;
    }
    const BVNodeId val = toBV64(getVal(state, v));
    if (auto c = capturedSite_.find(val); c != capturedSite_.end()) return c->second;
    if (isOpaqueResult(val)) return 0;
    if (val < ctx_.nodes().size() && ctx_.nodes()[val].op == BVOp::Const && (ctx_.nodes()[val].imm >> 48) == 0x00F0u) {
        return 0;   // a function
    }
    std::string path = state.heap.lookupObjPath(v);
    if (path.empty()) {
        if (inlineDepth == 0 && v >= fn.firstSourceParam() && v < fn.firstSourceParam() + fn.callerParamCount()) {
            path = "arg_" + std::to_string(v - fn.firstSourceParam());
        } else {
            return 0;
        }
    }
    const std::string resolved = state.heap.resolveObjPath(path);
    if (path.rfind("__local_", 0) == 0 || resolved.rfind("__local_", 0) == 0 ||
        state.heap.arrayPaths.count(resolved) || heapTable_.isArrayRoot(resolved) ||
        heapTable_.isStringRoot(path) || heapTable_.isCallbackRoot(path)) {
        return 0;
    }
    const std::string root = resolved.substr(0, resolved.find('.'));
    if (root != "this" && root.rfind("arg_", 0) != 0) return 0;   // a module's value is its own
    return ctx_.make_const(hashStringLiteral("given:" + resolved), 64);
}

std::string SymbolicIlBuilder::evalTypeOfInst(const il::Function& fn, const il::Instruction& inst,
                                              SymState& state, uint32_t inlineDepth) {
    using Op = il::Op;
    // A function, a string or an object is known by what the value is;
    // anything else by its kind, which may differ by path (`a ? null : 1`).
    std::string tag;
    BVNodeId kind = kindConst(kKindNumber);
    if (!inst.operands.empty()) {
        il::ValueId op0 = inst.operands[0];
        BVNodeId v0 = toBV64(getVal(state, op0));
        bool isFnTok = (v0 < ctx_.nodes().size() && ctx_.nodes()[v0].op == BVOp::Const &&
                        (ctx_.nodes()[v0].imm >> 48) == 0x00F0u);
        const std::string path = state.heap.lookupObjPath(op0);
        kind = effKind(state, op0);
        if (auto cap = capturedSite_.find(v0); cap != capturedSite_.end()) {
            // A variable of the function that made this one: undefined or
            // null by its kind, any other type an unknown of where it came from.
            if (inst.op != Op::TypeOfIs) return "typeof of a variable of the function that made this one";
            const auto kindIs = [&](uint64_t k) { return ctx_.make_binary(BVOp::Eq, kind, kindConst(k), 1); };
            BVNodeId hit;
            if (inst.immI32 == il::kTypeOfUndefined) {
                hit = kindIs(kKindNullish);
            } else {
                hit = ctx_.make_binary(
                    BVOp::And, kindIs(kKindNumber),
                    ctx_.make_uf("typeof", {cap->second, ctx_.make_const(static_cast<uint64_t>(inst.immI32), 64)}, 1), 1);
                if (inst.immI32 == il::kTypeOfObject) hit = ctx_.make_binary(BVOp::Or, hit, kindIs(kKindNull), 1);
                if (inst.immI32 == il::kTypeOfBoolean) hit = ctx_.make_binary(BVOp::Or, hit, kindIs(kKindBool), 1);
            }
            state.values[inst.result] = ctx_.make_ite(hit, floatMode_ ? f64One_ : one64_, zero64_);
            return {};
        }
        if (state.funcRefs.count(op0) || isFnTok || heapTable_.isCallbackRoot(path)) tag = "function";
        else if (state.heap.isStringValue(op0) || heapTable_.isStringRoot(path)) tag = "string";
        else if (kind == kindConst(kKindNumber) &&
                 (path.rfind("__local_", 0) == 0 || state.arrayValues.count(op0) ||
                  op0 == state.receiverId || state.heap.arrayPaths.count(state.heap.resolveObjPath(path)) ||
                  heapTable_.isArrayRoot(state.heap.resolveObjPath(path)))) tag = "object";
        else if (!path.empty() &&
                 (kind == kindConst(kKindNumber) ||
                  (op0 >= fn.firstSourceParam() && op0 < fn.firstSourceParam() + fn.callerParamCount() &&
                   inlineDepth == 0 && inst.op == Op::TypeOfIs))) {
            // A value given to the function (a parameter, a field of one):
            // an object if it is used as one, which may come later, else a
            // number. Which is a function of where it came from; its other
            // types (a function not yet called) are each an unknown test of
            // their own. A parameter is undefined or null only by its kind
            // (a field may be missing: that is unknown too).
            const std::string resolved = state.heap.resolveObjPath(path);
            const BVNodeId where = ctx_.make_const(hashStringLiteral(resolved), 64);
            const BVNodeId isObj = ctx_.make_uf("typeof:object", {where}, 1);
            if (inst.op == Op::TypeOfIs) {
                const bool isRoot = resolved.find('.') == std::string::npos;
                auto kindIs = [&](uint64_t k) {
                    for (uint64_t c = 0; c < 4; ++c) {
                        if (kind == kindConst(c)) return c == k ? one1_ : zero1_;
                    }
                    return ctx_.make_binary(BVOp::Eq, kind, kindConst(k), 1);
                };
                auto both = [&](BVNodeId a, BVNodeId b) {
                    return a == zero1_ || b == zero1_ ? zero1_ : a == one1_ ? b : b == one1_ ? a
                                                    : ctx_.make_binary(BVOp::And, a, b, 1);
                };
                const BVNodeId isNum = kindIs(kKindNumber);
                BVNodeId hit;
                if (inst.immI32 == il::kTypeOfObject) {
                    const BVNodeId obj = both(isNum, isObj), nul = kindIs(kKindNull);
                    hit = nul == zero1_ ? obj : ctx_.make_binary(BVOp::Or, obj, nul, 1);
                } else if (inst.immI32 == il::kTypeOfNumber) {
                    hit = both(isNum, ctx_.make_binary(BVOp::Xor, isObj, one1_, 1));
                } else if (inst.immI32 == il::kTypeOfUndefined && isRoot) {
                    hit = kindIs(kKindNullish);
                } else {
                    hit = both(isNum, ctx_.make_uf("typeof", {where, ctx_.make_const(static_cast<uint64_t>(inst.immI32), 64)}, 1));
                }
                state.values[inst.result] = ctx_.make_ite(hit, floatMode_ ? f64One_ : one64_, zero64_);
                return {};
            }
            // "object" or "number": six characters either way.
            BoundedSeq seq;
            seq.isString = true;
            seq.len = ctx_.make_const(6, 64);
            std::vector<BVNodeId> chars;
            for (size_t i = 0; i < 6; ++i) {
                seq.elems[i] = ctx_.make_ite(isObj, ctx_.make_const(static_cast<unsigned char>("object"[i]), 64),
                                             ctx_.make_const(static_cast<unsigned char>("number"[i]), 64));
                chars.push_back(seq.elems[i]);
            }
            storeBoundedSeqToNewLocal(state, inst.result, seq);
            state.arrayValues[inst.result] = std::move(chars);
            return {};
        }
    }
    static const char* const kNames[] = {"undefined", "object", "boolean", "number",
                                         "string", "symbol", "bigint", "function"};
    // What the kind says each kind's typeof is.
    auto isTag = [&](const char* name) -> BVNodeId {
        if (!tag.empty()) return tag == name ? one1_ : zero1_;
        const std::string n = name;
        auto kindIs = [&](uint64_t k) { return ctx_.make_binary(BVOp::Eq, kind, kindConst(k), 1); };
        if (n == "number") return kindIs(kKindNumber);
        if (n == "boolean") return kindIs(kKindBool);
        if (n == "undefined") return kindIs(kKindNullish);
        if (n == "object") return kindIs(kKindNull);
        return zero1_;
    };
    if (inst.op == Op::TypeOfIs) {
        const BVNodeId hit = (inst.immI32 >= 0 && inst.immI32 < il::kTypeOfNone) ? isTag(kNames[inst.immI32]) : zero1_;
        state.values[inst.result] = ctx_.make_ite(hit, floatMode_ ? f64One_ : one64_, zero64_);
        return {};
    }
    if (tag.empty()) {
        for (const char* n : {"number", "boolean", "undefined", "object"}) {
            const BVNodeId h = isTag(n);
            if (h == one1_) { tag = n; break; }
        }
    }
    if (tag.empty()) return "typeof a value whose type differs by path";
    evalBoxStringLiteral(tag, inst.result, state);
    return {};
}

}  // namespace bronze::check
