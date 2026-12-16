#include "check/prove_equiv_sym.h"
#include "check/big_stack.h"

#include <algorithm>
#include <atomic>
#include <limits>

namespace bronze::check {

using brass::verify::BVContext;
using brass::verify::BVNodeId;
using brass::verify::BVOp;

void SymbolicIlBuilder::canonicalizeSeqReturn(il::ValueId retOpId,
                                              SymState& state,
                                              std::string& retPath,
                                              BVNodeId& ret) {
    if (retPath.empty()) return;
    std::string resolved = state.heap.resolveObjPath(retPath);
    if (state.heap.isStringPath(resolved) || heapTable_.isStringRoot(resolved) ||
        (resolved.rfind("arg_", 0) == 0 && heapTable_.preferStringSeq())) {
        BoundedSeq seq;
        loadBoundedSeq(state, retOpId, /*asString=*/true, seq);
        ret = packBoundedStringNode(ctx_, seq.len, seq.elems);
        retPath.clear();
        return;
    }
    if (resolved.rfind("arg_", 0) == 0 &&
        (state.heap.arrayPaths.count(resolved) || heapTable_.isArrayRoot(resolved))) {
        BoundedSeq seq;
        loadBoundedSeq(state, retOpId, /*asString=*/false, seq);
        state.heap.writes["__ret.length"] = seq.len;
        for (size_t i = 0; i < kMaxBoundedSeqLen; ++i) {
            state.heap.writes["__ret." + std::to_string(i)] = seq.elems[i];
        }
        retPath = "__ret";
        ret = heapTable_.getObjectToken("__ret");
        return;
    }
    // An object the function made (a field of one that holds an object is
    // that object; one that holds a value is no object).
    if (resolved.rfind("__local_", 0) == 0 && resolved.find_first_of(".[") == std::string::npos) {
        auto isObjTokenExpr = [&](auto& self, BVNodeId nid) -> bool {
            if (nid >= ctx_.nodes().size()) return false;
            const auto& nd = ctx_.nodes()[nid];
            if (nd.op == BVOp::Const) return (nd.imm >> 32) == 0x00B10000ULL || (nd.imm >> 48) == 0x00F0ULL;
            if (nd.op == BVOp::Ite) return self(self, nd.b) || self(self, nd.c);
            return false;
        };
        std::map<std::string, BVNodeId> extraWrites;
        // What each holds is compared by its kind too (`null` is not 0).
        std::map<std::string, BVNodeId> extraKinds;
        auto kindFrom = [&](const std::string& src, const std::string& dst) {
            if (auto k = state.heap.writeKinds.find(src); k != state.heap.writeKinds.end()) extraKinds.try_emplace(dst, k->second);
        };
        std::string prefix = resolved + ".";
        // What it holds at a key known only at run time (`o[k] = v`): the
        // returned object's too. An object there is not followed into (its
        // token could be the same in both versions while what it holds is
        // not): a value no other run has, so the pair is not proven.
        const std::string symPrefix = resolved + "[@";
        // Its elements held as an array term (a store at an unknown index
        // into one read by index): the same term in both, or not proven.
        if (auto sa = state.heap.symArrays.find(resolved); sa != state.heap.symArrays.end()) {
            extraWrites["__ret.__elements"] =
                ctx_.make_uf("ret:elements:" + std::to_string(sa->second), {}, 64);
        }
        for (const auto& [wPath, wVal] : state.heap.writes) {
            if (wPath.rfind(symPrefix, 0) != 0) continue;
            if (isObjTokenExpr(isObjTokenExpr, wVal)) {
                static std::atomic<uint64_t> unique{0};
                extraWrites["__ret" + wPath.substr(resolved.size())] =
                    ctx_.make_uf("ret:object-at-unknown-key:" + std::to_string(unique.fetch_add(1)), {wVal}, 64);
            } else {
                extraWrites["__ret" + wPath.substr(resolved.size())] = wVal;
                kindFrom(wPath, "__ret" + wPath.substr(resolved.size()));
            }
        }
        for (const auto& [wPath, wVal] : state.heap.writes) {
            if (wPath.rfind(prefix, 0) != 0) continue;
            std::string suffix = wPath.substr(prefix.size());
            std::string subPath = state.heap.resolveObjPath(wPath);
            bool hasSubWrites = false;
            std::string childPref = wPath + ".";
            for (const auto& [ck, _] : state.heap.writes) {
                if (ck.rfind(childPref, 0) == 0) { hasSubWrites = true; break; }
            }
            if (subPath != wPath && subPath.rfind("__local_", 0) == 0) {
                std::string subPrefix = subPath + ".";
                for (const auto& [swPath, swVal] : state.heap.writes) {
                    if (swPath.rfind(subPrefix, 0) == 0) {
                        extraWrites["__ret." + suffix + "." + swPath.substr(subPrefix.size())] = swVal;
                        kindFrom(swPath, "__ret." + suffix + "." + swPath.substr(subPrefix.size()));
                    }
                }
                extraWrites["__ret." + suffix] = heapTable_.getObjectToken("__ret." + suffix);
            } else if (hasSubWrites || isObjTokenExpr(isObjTokenExpr, wVal)) {
                extraWrites.try_emplace("__ret." + suffix, heapTable_.getObjectToken("__ret." + suffix));
            } else {
                if (extraWrites.try_emplace("__ret." + suffix, wVal).second) kindFrom(wPath, "__ret." + suffix);
            }
        }
        for (const auto& [k, v] : extraWrites) {
            state.heap.writes[k] = v;
        }
        for (const auto& [k, v] : extraKinds) state.heap.writeKinds[k] = v;
        retPath = "__ret";
        ret = heapTable_.getObjectToken("__ret");
        return;
    }
    // An object module init made: it is itself (the same one each call), and
    // what it holds, and the module's objects it reaches hold, is what the
    // caller reads: their fields are compared too.
    if (resolved.rfind("__mod_", 0) == 0 && resolved.find_first_of(".[") == std::string::npos) {
        std::set<std::string> seen{resolved};
        std::vector<std::string> work{resolved};
        std::map<std::string, BVNodeId> extra;
        auto tokensIn = [&](auto& self, BVNodeId nid, int depth, std::vector<std::string>& out) -> void {
            if (nid >= ctx_.nodes().size() || depth > 8) return;
            const auto& nd = ctx_.nodes()[nid];
            if (nd.op == BVOp::Const && (nd.imm >> 48) == 0x00B1u) out.push_back(heapTable_.pathOfToken(nid));
            if (nd.op == BVOp::Ite) {
                self(self, nd.b, depth + 1, out);
                self(self, nd.c, depth + 1, out);
            }
        };
        while (!work.empty()) {
            const std::string obj = work.back();
            work.pop_back();
            const std::string prefix = obj + ".";
            for (const auto& [wPath, wVal] : state.heap.writes) {
                if (wPath.rfind(prefix, 0) != 0) continue;
                extra["__retmod:" + wPath] = wVal;
                if (auto k = state.heap.writeKinds.find(wPath); k != state.heap.writeKinds.end())
                    state.heap.writeKinds["__retmod:" + wPath] = k->second;
                std::vector<std::string> paths;
                tokensIn(tokensIn, wVal, 0, paths);
                for (const std::string& p : paths) {
                    const std::string root = SymbolicHeapState::rootOfPath(p);
                    if (root.rfind("__mod_", 0) == 0 && seen.insert(root).second) work.push_back(root);
                }
            }
            for (const auto& [from, to] : state.heap.propObjAliases) {
                if (from.rfind(prefix, 0) != 0) continue;
                const std::string root = SymbolicHeapState::rootOfPath(to);
                extra["__retmod:" + from] = heapTable_.getObjectToken(root);
                if (root.rfind("__mod_", 0) == 0 && seen.insert(root).second) work.push_back(root);
            }
        }
        for (const auto& [k, v] : extra) state.heap.writes[k] = v;
    }
}

static bool evalIlFunctionSymbolicHere(brass::verify::BVContext& ctx,
                                       const il::Module& mod,
                                       const il::Function& fn,
                                       const std::vector<brass::verify::BVNodeId>& argNodes,
                                       bool strictJs32Bitwise,
                                       brass::verify::BVNodeId* outRetNode,
                                       std::string* outReason,
                                       SymbolicHeapTable* sharedHeapTable,
                                       SymbolicHeapState* outFinalHeap,
                                       bool* outHitLoopUnrollBound,
                                       brass::verify::BVNodeId* outThrewNode,
                                       brass::verify::BVNodeId* outExceededBoundNode,
                                       ProofBounds* outBounds,
                                       brass::verify::BVNodeId* outRetKind,
                                       const std::vector<std::string>* argRootPaths,
                                       const std::map<std::string, std::string>* seedAliases,
                                       const std::vector<brass::verify::BVNodeId>* argKinds,
                                       brass::verify::BVNodeId* outUndefUse);

bool evalIlFunctionSymbolic(brass::verify::BVContext& ctx,
                            const il::Module& mod,
                            const il::Function& fn,
                            const std::vector<brass::verify::BVNodeId>& argNodes,
                            bool strictJs32Bitwise,
                            brass::verify::BVNodeId* outRetNode,
                            std::string* outReason,
                            SymbolicHeapTable* sharedHeapTable,
                            SymbolicHeapState* outFinalHeap,
                            bool* outHitLoopUnrollBound,
                            brass::verify::BVNodeId* outThrewNode,
                            brass::verify::BVNodeId* outExceededBoundNode,
                            ProofBounds* outBounds,
                            brass::verify::BVNodeId* outRetKind,
                            const std::vector<std::string>* argRootPaths,
                            const std::map<std::string, std::string>* seedAliases,
                            const std::vector<brass::verify::BVNodeId>* argKinds,
                            brass::verify::BVNodeId* outUndefUse) {
    // On a stack of its own: each path it follows is a call (see
    // kMaxPathNesting), deeper than a caller's thread may hold.
    bool result = false;
    runOnStack(kSymbolicEvalStack, [&] {
        result = evalIlFunctionSymbolicHere(ctx, mod, fn, argNodes, strictJs32Bitwise, outRetNode, outReason,
                                            sharedHeapTable, outFinalHeap, outHitLoopUnrollBound, outThrewNode,
                                            outExceededBoundNode, outBounds, outRetKind, argRootPaths, seedAliases,
                                            argKinds, outUndefUse);
    });
    return result;
}

bool evalIlFunctionSymbolicHere(brass::verify::BVContext& ctx,
                                const il::Module& mod,
                                const il::Function& fn,
                                const std::vector<brass::verify::BVNodeId>& argNodes,
                                bool strictJs32Bitwise,
                                brass::verify::BVNodeId* outRetNode,
                                std::string* outReason,
                                SymbolicHeapTable* sharedHeapTable,
                                SymbolicHeapState* outFinalHeap,
                                bool* outHitLoopUnrollBound,
                                brass::verify::BVNodeId* outThrewNode,
                                brass::verify::BVNodeId* outExceededBoundNode,
                                ProofBounds* outBounds,
                                brass::verify::BVNodeId* outRetKind,
                                const std::vector<std::string>* argRootPaths,
                                const std::map<std::string, std::string>* seedAliases,
                                const std::vector<brass::verify::BVNodeId>* argKinds,
                                brass::verify::BVNodeId* outUndefUse) {
    SymbolicIlBuilder builder(ctx, mod, strictJs32Bitwise, sharedHeapTable);
    if (seedAliases) builder.setSeedAliases(*seedAliases);
    auto out = builder.evalFunction(fn, argNodes, 0, nullptr, "this", argRootPaths, 0, nullptr, false,
                                    UINT32_MAX, nullptr, nullptr, argKinds);
    if (outUndefUse) *outUndefUse = builder.undefUse();
    if (outHitLoopUnrollBound) *outHitLoopUnrollBound = builder.hitLoopUnrollBound();
    if (outBounds) *outBounds = builder.boundsUsed();
    if (!out.supported || !out.hasReturn) {
        if (outReason) *outReason = out.unsupportedReason;
        return false;
    }
    if (outRetNode) *outRetNode = out.returnVal;
    builder.dropUnchangedModuleFields(out.finalHeap);
    if (outFinalHeap) *outFinalHeap = std::move(out.finalHeap);
    if (outThrewNode) *outThrewNode = (out.threwNode != 0) ? out.threwNode : ctx.make_const(0, 1);
    if (outExceededBoundNode) *outExceededBoundNode = (out.exceededBoundNode != 0) ? out.exceededBoundNode : ctx.make_const(0, 1);
    if (outRetKind) {
        *outRetKind = (out.returnKind != kNoKind) ? out.returnKind : ctx.make_const(kKindNumber, kKindWidth);
    }
    return true;
}

}  // namespace bronze::check
