#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <verify/bv_solver.hpp>

#include "il/il.h"

namespace bronze::check {

inline constexpr size_t kMaxBoundedSeqLen = 8;

struct BoundedSeq {
    brass::verify::BVNodeId len = 0;
    brass::verify::BVNodeId elems[kMaxBoundedSeqLen] = {};
    bool isString = false;
};

// Shared table of canonical initial symbolic values for object fields and buffer
// elements read during symbolic IL execution (`this.x`, `arg_0.x`, `this.elements.0`,
// `arg_0[@idx]`, etc.). Sharing one table between `oldFn` and `newFn` ensures both
// functions read identical BVNodeIds for the same input property or buffer element.
class SymbolicHeapTable {
public:
    explicit SymbolicHeapTable(brass::verify::BVContext& ctx, bool floatMode = false)
        : ctx_(ctx), floatMode_(floatMode) {}

    brass::verify::BVContext& ctx() { return ctx_; }
    const brass::verify::BVContext& ctx() const { return ctx_; }

    bool isFloatMode() const { return floatMode_; }
    void noteInitNeedsFloat() { initNeedsFloat_ = true; }
    bool initNeedsFloat() const { return initNeedsFloat_; }
    void setFloatMode(bool floatMode) { floatMode_ = floatMode; }

    int32_t domainMin() const { return domainMin_; }
    int32_t domainMax() const { return domainMax_; }
    void setDomainBounds(int32_t dMin, int32_t dMax) {
        domainMin_ = dMin;
        domainMax_ = dMax;
    }

    bool preferStringSeq() const { return preferStringSeq_; }
    void setPreferStringSeq(bool v) { preferStringSeq_ = v; }

    // Every parameter is a 32-bit integer (bro.solve, layout predicates). A
    // number turned into a string then has digits this model does not have,
    // so the conversion refuses instead of passing the number through.
    bool numericParams() const { return numericParams_; }
    void setNumericParams(bool v) { numericParams_ = v; }

    bool allowUfCalls() const { return allowUfCalls_; }
    void setAllowUfCalls(bool v) { allowUfCalls_ = v; }

    // Field keys either version compares with undefined or null: such a field
    // of an object given to the function may be missing or null.
    const std::set<std::string>& nullTestedKeys() const { return nullTestedKeys_; }
    void setNullTestedKeys(std::set<std::string> keys) { nullTestedKeys_ = std::move(keys); }

    // Calls outside the module (a host API, a builtin not modelled, a
    // function value from the input) as functions of what they can see:
    // the same call, with the same arguments, after the same calls and on
    // the same heap, returns the same value and leaves the same heap in the
    // old and new versions alike. Each call is a step of a "world": the
    // world before it, its callee and arguments, and every field it can
    // reach key it. After it, every field it can reach is unknown (a
    // function of the world and the field's path). Such a call is assumed
    // not to call back into the module. Only equivalence turns this on.
    bool opaqueCalls() const { return opaqueCalls_; }
    void setOpaqueCalls(bool v) { opaqueCalls_ = v; }
    // The names a method call could resolve to in either module: a call
    // by such a name is the module's own function, not one outside it.
    void addModuleNames(const il::Module& mod);
    bool moduleDefines(const std::string& method) const;
    // The objects module init made (`__local_<n>`, n below the count): they
    // outlive a call, so what a function leaves in them is compared. Each
    // version's init is noted with how its variables and fields hold them;
    // where the versions differ in that, which object is which is not known.
    void noteModuleObjects(uint32_t count, const std::string& signature);
    bool isModuleObjectPath(const std::string& path) const;
    // Whether what a function leaves at `path` is compared: a field of an
    // object outliving the call (not one the function made).
    bool comparedPath(const std::string& path) const;
    bool moduleObjectsDiffer() const { return moduleObjectsDiffer_; }
    void noteOpaqueCall(const std::string& name) { opaqueCallNames_.insert(name); }
    const std::set<std::string>& opaqueCallNames() const { return opaqueCallNames_; }
    // The globals (first name, past `globalThis.`) a version set a field of
    // as a call outside (SymbolicIlBuilder::setOutside): what is read of them
    // after is the world's.
    void noteGlobalSetOutside(const std::string& name) { globalsSetOutside_.insert(name); }
    bool globalSetOutside(const std::string& name) const { return globalsSetOutside_.count(name) > 0; }
    bool anySymbolicArrays() const { return !symArrayVars_.empty(); }
    // The world before any call (a marker; a heap with no calls has world 0).
    brass::verify::BVNodeId worldStart();
    enum class FieldKind { Value, Length, Char };
    // The value of the unwritten field `path` in world `world`: `initial()`
    // where no call was made, else a function of the world and the path.
    // `idx` (non-zero) is a symbolic index the read is of. A length is
    // within [0, 8] as an input's is, and a value within the domain.
    template <class Initial>
    brass::verify::BVNodeId readInWorld(brass::verify::BVNodeId world,
                                        const std::string& path,
                                        brass::verify::BVNodeId idx,
                                        FieldKind kind,
                                        Initial&& initial) {
        if (world == worldStart()) return initial();
        const brass::verify::BVNode n = ctx_.nodes()[world];
        if (n.op == brass::verify::BVOp::Ite) {
            brass::verify::BVNodeId t = readInWorld(n.b, path, idx, kind, initial);
            brass::verify::BVNodeId f = readInWorld(n.c, path, idx, kind, initial);
            return t == f ? t : ctx_.make_ite(n.a, t, f);
        }
        return havocField(world, path, idx, kind);
    }
    brass::verify::BVNodeId havocField(brass::verify::BVNodeId world,
                                       const std::string& path,
                                       brass::verify::BVNodeId idx,
                                       FieldKind kind);
    // Field values read after a call, constrained to the domain as inputs are.
    const std::vector<brass::verify::BVNodeId>& havocValues() const { return havocValues_; }

    void seedSymbolicArray(const std::string& basePath,
                           uint32_t idxWidth = 64,
                           uint32_t elemWidth = 64);
    bool hasSymbolicArray(const std::string& basePath) const {
        return symArrayVars_.count(basePath) > 0;
    }
    brass::verify::BVNodeId getSymbolicArrayVar(const std::string& basePath) const {
        auto it = symArrayVars_.find(basePath);
        return (it != symArrayVars_.end()) ? it->second : 0u;
    }

    // Returns the canonical 64-bit sign-extended symbolic variable for `path`.
    brass::verify::BVNodeId getInitialVal(const std::string& path);

    // Returns a symbolic length variable for `path` (`base.length`) constrained to [0, 8].
    brass::verify::BVNodeId getBoundedLenVal(const std::string& path, bool isString);

    // Returns a symbolic character code variable for `path` (`base.k`) constrained to [0, 127].
    brass::verify::BVNodeId getCharCodeVal(const std::string& path);

    void markStringRoot(const std::string& basePath);
    void markArrayRoot(const std::string& basePath);
    void seedFixedArray(const std::string& basePath,
                        uint32_t len,
                        const std::vector<brass::verify::BVNodeId>& elemNodes);
    void seedFixedString(const std::string& basePath,
                         brass::verify::BVNodeId lenNode,
                         const std::vector<brass::verify::BVNodeId>& charNodes);
    void seedObjectField(const std::string& basePath,
                         const std::string& field,
                         brass::verify::BVNodeId valNode);
    void seedAllowedRoot(const std::string& basePath) { allowedRoots_.insert(basePath); }
    bool isAllowedRoot(const std::string& basePath) const { return allowedRoots_.count(basePath) > 0; }
    void seedCallbackRoot(const std::string& basePath) {
        callbackRoots_.insert(basePath);
        allowedRoots_.insert(basePath);
    }
    bool isCallbackRoot(const std::string& basePath) const { return callbackRoots_.count(basePath) > 0; }
    uint32_t fixedArrayLen(const std::string& basePath) const {
        auto it = fixedArrayLens_.find(basePath);
        return (it != fixedArrayLens_.end()) ? it->second : 0u;
    }
    bool isStringRoot(const std::string& basePath) const { return stringRoots_.count(basePath) > 0; }
    bool isArrayRoot(const std::string& basePath) const { return arrayRoots_.count(basePath) > 0; }
    // How many roots are known to be strings or arrays: a run that learns
    // one (reading it as such) changes how a later run reads it.
    size_t learnedRoots() const { return stringRoots_.size() + arrayRoots_.size(); }
    bool hasBoundedLen(const std::string& basePath) const {
        return stringRoots_.count(basePath) > 0 || arrayRoots_.count(basePath) > 0 ||
               boundedLenPaths_.count(basePath + ".length") > 0;
    }
    bool isBoundedLenPath(const std::string& path) const { return boundedLenPaths_.count(path) > 0; }
    bool isCharCodePath(const std::string& path) const { return charCodePaths_.count(path) > 0; }
    bool usedBoundedStringLen() const { return usedBoundedStringLen_; }
    bool usedBoundedArrayLen() const { return usedBoundedArrayLen_; }
    void setBoundedUsed(bool arr, bool str) { usedBoundedArrayLen_ = arr; usedBoundedStringLen_ = str; }

    brass::verify::BVNodeId buildBoundedSeqConstraintCond();
    // Every node the bounded string/array model made: the lengths and
    // characters buildBoundedSeqConstraintCond bounds, and the elements of
    // roots read as bounded sequences.
    std::unordered_set<brass::verify::BVNodeId> boundedModelNodes() const;
    // What module init built from the bounded model (its bound set aside
    // when init ends): the roots of the objects holding such a term, and
    // whether its calls were made over one. A function reading one of them
    // is proven only within the bound (noteInitRead), since a term read can
    // fold the bounded value away (`n > 9` of an n held at most 8 is false).
    // (Both versions' inits note theirs into the one table: the union.)
    void setInitBounded(bool arr, bool str, const std::set<std::string>& roots, bool world) {
        initBoundedArr_ = initBoundedArr_ || arr;
        initBoundedStr_ = initBoundedStr_ || str;
        initBoundedRoots_.insert(roots.begin(), roots.end());
        initBoundedWorld_ = initBoundedWorld_ || world;
    }
    // Whether a read of `path` (a field, a variable, or all under one: an
    // element at a computed index, a sequence) reads what init built from the
    // bounded model: one of the paths it wrote so (an element at a computed
    // index stands for every element of its array), or one under one.
    bool initBoundedAt(const std::string& path) const {
        if (initBoundedRoots_.empty()) return false;
        // At or under one.
        for (size_t i = 0; i <= path.size(); ++i) {
            if (i < path.size() && path[i] != '.' && path[i] != '[') continue;
            if (initBoundedRoots_.count(path.substr(0, i))) return true;
        }
        // One under it.
        for (const char* sep : {".", "["}) {
            const std::string pre = path + sep;
            auto it = initBoundedRoots_.lower_bound(pre);
            if (it != initBoundedRoots_.end() && it->compare(0, pre.size(), pre) == 0) return true;
        }
        return false;
    }
    void noteInitRead(const std::string& path) {
        if (!initBoundedAt(path)) return;
        usedBoundedArrayLen_ = usedBoundedArrayLen_ || initBoundedArr_;
        usedBoundedStringLen_ = usedBoundedStringLen_ || initBoundedStr_;
    }
    // What a call is given (in its key) is not folded: as its world, it
    // bounds the pair only where the inits differ.
    void noteInitKey(const std::string& path) {
        if (initBoundedAt(path)) initWorldRead_ = true;
    }
    // A call made over that world: it bounds the pair where the versions'
    // inits differ (folded alike in both, the same init's world is one term).
    void noteInitWorldRead() { initWorldRead_ = initWorldRead_ || initBoundedWorld_; }
    bool initWorldRead() const { return initWorldRead_; }
    bool initBoundedArr() const { return initBoundedArr_; }
    bool initBoundedStr() const { return initBoundedStr_; }

    // Returns a deterministic non-zero 64-bit identity token for an object reference
    // (`"this"`, `"arg_0"`, `"__local_0"`, etc.) so `return this;` matches across pairs.
    brass::verify::BVNodeId getObjectToken(const std::string& rootPath);
    // The object whose token `tok` is, or "".
    std::string pathOfToken(brass::verify::BVNodeId tok) const {
        for (const auto& [p, t] : objectTokens_) {
            if (t == tok) return p;
        }
        return {};
    }

    void recordAliasedRoots(const std::string& rootA,
                            const std::string& rootB,
                            brass::verify::BVNodeId eqCond);

    // Builds a 1-bit conjunction enforcing `(eqCond => heap:rootA.k == heap:rootB.k)`
    // across all accessed suffixes `.k` for any pair of roots tested with `===`/`!==`,
    // or returns 0 if no alias comparisons were recorded.
    brass::verify::BVNodeId buildAliasCongruenceCond();

    const std::vector<std::string>& varPaths() const { return varPaths_; }
    const std::vector<brass::verify::BVNodeId>& varNodes() const { return varNodes_; }

    // The objects a run used: each path read or written through (`this`,
    // `arg_0`, `this.p`, ...), and those it wrote a field of. The objects
    // whose aliasing compareIlFunctionPair enumerates.
    void noteReceiver(const std::string& path) {
        receivers_.insert(path);
    }
    void noteWritten(const std::string& path) { written_.insert(path); }
    const std::set<std::string>& receivers() const { return receivers_; }
    const std::set<std::string>& written() const { return written_; }
    // Two paths a run compared with === / !== (their identities).
    void noteCompared(const std::string& a, const std::string& b) { compared_.insert({std::min(a, b), std::max(a, b)}); }
    const std::set<std::pair<std::string, std::string>>& compared() const { return compared_; }

private:
    bool opaqueCalls_ = false;
    uint32_t moduleObjCount_ = 0;
    bool moduleObjNoted_ = false;
    bool moduleObjectsDiffer_ = false;
    std::string moduleObjSignature_;
    std::vector<std::pair<std::string, std::string>> moduleNames_;
    std::set<std::string> opaqueCallNames_;
    std::set<std::string> globalsSetOutside_;
    brass::verify::BVNodeId worldStart_ = 0;
    std::vector<brass::verify::BVNodeId> havocValues_;
    std::vector<brass::verify::BVNodeId> havocLens_;
    std::vector<brass::verify::BVNodeId> havocChars_;
    std::set<std::string> receivers_;
    std::set<std::string> written_;
    std::set<std::pair<std::string, std::string>> compared_;
    struct AliasedRootPair {
        std::string rootA;
        std::string rootB;
        brass::verify::BVNodeId eqCond = 0;
    };
    brass::verify::BVContext& ctx_;
    bool floatMode_ = false;
    bool initNeedsFloat_ = false;
    int32_t domainMin_ = INT32_MIN;
    int32_t domainMax_ = INT32_MAX;
    bool preferStringSeq_ = false;
    bool numericParams_ = false;
    bool allowUfCalls_ = false;
    std::set<std::string> nullTestedKeys_;
    bool usedBoundedStringLen_ = false;
    bool usedBoundedArrayLen_ = false;
    bool initBoundedArr_ = false;
    bool initBoundedStr_ = false;
    bool initBoundedWorld_ = false;
    bool initWorldRead_ = false;
    std::set<std::string> initBoundedRoots_;
    std::unordered_map<std::string, brass::verify::BVNodeId> symArrayVars_;
    std::unordered_map<std::string, brass::verify::BVNodeId> initialVals_;
    std::unordered_map<std::string, brass::verify::BVNodeId> objectTokens_;
    std::vector<std::string> varPaths_;
    std::vector<brass::verify::BVNodeId> varNodes_;
    std::vector<AliasedRootPair> aliasedPairs_;
    std::unordered_set<std::string> stringRoots_;
    std::unordered_set<std::string> arrayRoots_;
    std::unordered_map<std::string, uint32_t> fixedArrayLens_;
    std::unordered_set<std::string> boundedLenPaths_;
    std::unordered_set<std::string> charCodePaths_;
    std::unordered_set<std::string> allowedRoots_;
    std::unordered_set<std::string> callbackRoots_;
};

struct PendingDivInfo {
    brass::verify::BVNodeId num = 0;
    brass::verify::BVNodeId den = 0;
    brass::verify::BVNodeId intOffset = 0;
};

struct ObjComparisonInfo {
    std::string lhsPath;
    std::string rhsPath;
    bool isEq = true;
};

// Per-path symbolic object/buffer state tracking object reference aliases and
// mutated property/element paths (`this.x`, `this.elements.0`, `arg_0[@i]`, etc.).
struct SymbolicHeapState {
    std::unordered_map<il::ValueId, std::string> objPaths;
    std::unordered_map<uint64_t, std::string> envObjPaths;
    std::unordered_map<std::string, std::string> propObjAliases;
    std::unordered_set<std::string> stringPaths;
    std::unordered_set<std::string> arrayPaths;
    std::unordered_map<il::ValueId, ObjComparisonInfo> objComparisons;
    std::unordered_map<il::ValueId, PendingDivInfo> divResults;
    std::unordered_map<brass::verify::BVNodeId, brass::verify::BVInterval> refinedIntervals;
    std::map<std::string, brass::verify::BVNodeId> writes;
    // The kind (2-bit: boolean, undefined, null) of what `writes` holds at a
    // path, where it is not a number.
    std::map<std::string, brass::verify::BVNodeId> writeKinds;
    // writeKinds at `path`, a number's kind where none is recorded.
    brass::verify::BVNodeId kindAt(SymbolicHeapTable& table, const std::string& path) const;
    std::map<std::string, uint32_t> propFuncRefs;
    std::map<std::string, uint32_t> propFuncEnvs;
    std::map<std::string, std::string> propGlobalRefs;
    std::unordered_map<std::string, brass::verify::BVNodeId> symArrays;
    uint32_t localObjCounter = 0;
    // Objects made now are module init's (`__mod_<n>`): they outlive a call.
    bool madeByModuleInit = false;
    // Every field module init left, as it left it (shared by the states made
    // from it): what a function's final heap holds unchanged from there is
    // init's, not the function's.
    std::shared_ptr<const std::map<std::string, brass::verify::BVNodeId>> initWrites;
    // The world after the calls outside the module made so far (0: none;
    // see SymbolicHeapTable::opaqueCalls), and the objects the function
    // allocated that such a call can reach.
    brass::verify::BVNodeId world = 0;
    // The world the compared function began in (what module init's calls
    // left): one that makes no call outside ends in it.
    brass::verify::BVNodeId startWorld = 0;
    std::set<std::string> escapedLocals;
    // Fields of objects module init made that the function itself did not
    // store to: each holds, on every path, what init left there or what a
    // call outside left (SymbolicIlBuilder::dropUnchangedModuleFields).
    std::set<std::string> leftAsFound;
    // Typed arrays this path made of a length or an array (not over a
    // buffer, which may be resizable): each one's length is what it was made
    // with, for good, whatever a call outside does.
    std::set<std::string> fixedLength;

    // Whether an unwritten field at `path` may have been changed by a call
    // outside the module: some call was made, and the object is not one the
    // function allocated and kept to itself, nor a string (strings are not
    // changed).
    bool fieldAfterCalls(const SymbolicHeapTable& table, const std::string& path) const;
    // The world a read of `path` is made in: for an argument's or `this`'s
    // field, where the function has made no call outside yet, the start (what
    // the caller hands in is its input, whatever module init's calls did).
    brass::verify::BVNodeId readWorld(SymbolicHeapTable& table, const std::string& path) const;
    // Whether anything was set at `base.key` (or under it), or at an index
    // of `base` not known.
    bool writtenUnder(const std::string& base, const std::string& key) const;
    // Whether a field object read from `path` is not known after a call
    // (one may have put another object there).
    bool objectAfterCalls(const SymbolicHeapTable& table, const std::string& path) const;
    static std::string rootOfPath(const std::string& p);

    std::string resolveObjPath(const std::string& p) const;
    bool isStringPath(const std::string& p) const;
    bool isStringValue(il::ValueId id) const;

    void initFunctionHeap(SymbolicHeapTable& table,
                          const il::Function& fn,
                          std::unordered_map<il::ValueId, brass::verify::BVNodeId>& valMap,
                          const std::string& thisPath = "this",
                          const std::vector<std::string>* callerArgPaths = nullptr);

    std::string lookupObjPath(il::ValueId id) const;

    void propagateAlias(il::ValueId src, il::ValueId dst);
    void propagateEnvSet(uint64_t envKey, il::ValueId src);
    void propagateEnvGet(uint64_t envKey, il::ValueId dst);

    void recordObjComparison(il::ValueId resultId, il::ValueId lhsId, il::ValueId rhsId, bool isEq);
    void unifyBranchAlias(SymbolicHeapTable& table,
                          il::ValueId condValId,
                          brass::verify::BVNodeId condBool1,
                          bool isTrueBranch);

    brass::verify::BVNodeId createLocalObject(SymbolicHeapTable& table, il::ValueId resultId);

    bool evalPropGet(SymbolicHeapTable& table,
                     il::ValueId recvId,
                     const std::string& key,
                     il::ValueId resultId,
                     brass::verify::BVNodeId& outVal,
                     bool* outIsUndefined = nullptr);

    bool evalPropSet(SymbolicHeapTable& table,
                     il::ValueId recvId,
                     const std::string& key,
                     brass::verify::BVNodeId valNode,
                     il::ValueId valId = il::kNoValue);

    bool evalElemGet(SymbolicHeapTable& table,
                     il::ValueId recvId,
                     brass::verify::BVNodeId idxNode,
                     il::ValueId resultId,
                     brass::verify::BVNodeId& outVal,
                     bool* outIsUndefined = nullptr);

    bool evalElemSet(SymbolicHeapTable& table,
                     il::ValueId recvId,
                     brass::verify::BVNodeId idxNode,
                     brass::verify::BVNodeId valNode,
                     il::ValueId valId = il::kNoValue);
    // The key (an index or a short string, as a node) of `wPath` where it is
    // an element or own field of the object at `base`; 0 otherwise.
    brass::verify::BVNodeId elementKeyNode(SymbolicHeapTable& table, const std::string& base,
                                           const std::string& wPath) const;

    brass::verify::BVNodeId getFinalValue(SymbolicHeapTable& table,
                                          const std::string& path) const;
    // The value of a field the function did not write, before any call.
    brass::verify::BVNodeId unwrittenValue(SymbolicHeapTable& table,
                                           const std::string& path) const;

    static SymbolicHeapState mergeBranches(SymbolicHeapTable& table,
                                           brass::verify::BVNodeId condNode,
                                           const SymbolicHeapState& tHeap,
                                           const SymbolicHeapState& fHeap,
                                           brass::verify::BVNodeId tRet = 0,
                                           brass::verify::BVNodeId tThrew = 0,
                                           brass::verify::BVNodeId fRet = 0,
                                           brass::verify::BVNodeId fThrew = 0,
                                           brass::verify::BVNodeId mergedRet = 0);

    // Returns a 1-bit BVNodeId that is non-zero iff any non-local mutated property
    // or buffer element differs between `oldHeap` and `newHeap`, or 0 if identical.
    static brass::verify::BVNodeId buildHeapMismatchCond(SymbolicHeapTable& table,
                                                         const SymbolicHeapState& oldHeap,
                                                         const SymbolicHeapState& newHeap,
                                                         std::vector<std::string>* outCheckedPaths = nullptr);
};

int tryFoldRefinedBranchCond(
    const brass::verify::BVContext& ctx,
    brass::verify::BVNodeId condNode,
    int32_t dMin,
    int32_t dMax,
    const std::unordered_map<brass::verify::BVNodeId, brass::verify::BVInterval>& refined);

// Evaluates `Op::Div` or `Op::Mod` at `blk.instructions[instIdx]` with IEEE-754
// float-division awareness: only lowers `Op::Div` to integer division when
// consumed by integer truncation (`| 0`, `Math.trunc`, `Math.floor`, `Math.ceil`)
// or when the dividend is provably an exact multiple of the constant divisor.
bool evalDivOrModSymbolic(brass::verify::BVContext& ctx,
                          const il::Module& mod,
                          const il::Function& fn,
                          const il::Block& blk,
                          size_t instIdx,
                          brass::verify::BVNodeId a,
                          brass::verify::BVNodeId b,
                          SymbolicHeapState& heap,
                          brass::verify::BVNodeId& outVal,
                          std::string* outReason = nullptr,
                          int32_t domainMin = INT32_MIN,
                          int32_t domainMax = INT32_MAX);

// Evaluates `Math.floor` or `Math.ceil` on `argVal`, using exact integer
// floor/ceil division when `argId` was produced by `Op::Div(num, den)`.
brass::verify::BVNodeId evalFloorOrCeilSymbolic(brass::verify::BVContext& ctx,
                                                SymbolicHeapState& heap,
                                                il::ValueId argId,
                                                brass::verify::BVNodeId argVal,
                                                bool isCeil,
                                                int32_t domainMin = INT32_MIN,
                                                int32_t domainMax = INT32_MAX);

uint64_t hashStringLiteral(std::string_view s);

brass::verify::BVNodeId makeClz32Symbolic(brass::verify::BVContext& ctx,
                                          brass::verify::BVNodeId val64);

brass::verify::BVNodeId evalPowSymbolic(brass::verify::BVContext& ctx,
                                        brass::verify::BVNodeId base64,
                                        brass::verify::BVNodeId exp64,
                                        bool& ok,
                                        int32_t domainMin = INT32_MIN,
                                        int32_t domainMax = INT32_MAX);

const il::Function* findMethodCalleeInModule(const il::Module& mod,
                                             const SymbolicHeapState& heap,
                                             const std::string& recvPath,
                                             const std::string& method);

// The class (constructor function index) whose method fn is, from its
// `Cls.method` name, or UINT32_MAX.
uint32_t ownerCtorOf(const il::Module& mod, const il::Function& fn);

// The method `method` of the class whose constructor is mod.functions[ctorIdx]
// (the function named `Cls.method`), or null. An instance's methods are its
// class's as declared: a subclass overriding one is not modelled.
const il::Function* classMethodOf(const il::Module& mod, uint32_t ctorIdx, const std::string& method);

// Evaluates `Math.*`, `Number.*`, `String.*`, `Object.*`, and `Array.*` global
// method calls, returning true if handled (or if an explicit error was set in
// `*outErr`).
bool evalGlobalMethodCallSymbolic(brass::verify::BVContext& ctx,
                                  SymbolicHeapTable& heapTable,
                                  SymbolicHeapState& heap,
                                  const std::string& globalName,
                                  const std::string& method,
                                  const std::vector<il::ValueId>& operands,
                                  const std::vector<brass::verify::BVNodeId>& opVals,
                                  il::ValueId resultId,
                                  brass::verify::BVNodeId& outVal,
                                  std::vector<brass::verify::BVNodeId>* outArrayLiteral,
                                  std::string* outErr);

void minimizeCounterexampleModel(const brass::verify::BVContext& ctx,
                                 brass::verify::BVNodeId badCond,
                                 size_t totalVars,
                                 int32_t domainMin,
                                 int32_t domainMax,
                                 std::vector<uint64_t>& bestModel);

void minimizeFloatCounterexampleModel(const brass::verify::BVContext& ctx,
                                      brass::verify::BVNodeId badCond,
                                      size_t totalVars,
                                      std::vector<uint64_t>& bestModel);

uint32_t computeFunctionSymbolicLoopBound(const il::Function& fn,
                                          std::vector<uint8_t>& outInCycle);

bool functionRequiresFloatMode(const il::Module& mod, const il::Function& fn);
bool functionUsesStringOps(const il::Module& mod, const il::Function& fn);

uint64_t packConcreteString64(std::string_view s);
// A global of the host held as `__fn_<name>` (a module function's object is
// `__fn_<index>`): its fields are the host's, not the function's own.
bool isHostGlobalPath(const std::string& path);
// `base[@<idx node>]`: an element written at an index known only at run time.
bool parseSymbolicIdxPath(const std::string& path, std::string& outBase, brass::verify::BVNodeId& outIdxNode);
brass::verify::BVNodeId packBoundedStringNode(brass::verify::BVContext& ctx,
                                              brass::verify::BVNodeId len,
                                              const brass::verify::BVNodeId elems[kMaxBoundedSeqLen]);
brass::verify::BVNodeId selectBoundedSeqElem(brass::verify::BVContext& ctx,
                                             const BoundedSeq& seq,
                                             brass::verify::BVNodeId idx,
                                             brass::verify::BVNodeId defaultVal = 0);

brass::verify::BVNodeId makeF64ConstNode(brass::verify::BVContext& ctx, double d);

brass::verify::BVNodeId evalFloatToInt32Node(brass::verify::BVContext& ctx,
                                             brass::verify::BVNodeId f64);

brass::verify::BVNodeId roundSignedInt64AsDouble(brass::verify::BVContext& ctx,
                                                 brass::verify::BVNodeId val);

brass::verify::BVInterval getSignedInterval64(const brass::verify::BVContext& ctx,
                                              brass::verify::BVNodeId id,
                                              int32_t domainMin = INT32_MIN,
                                              int32_t domainMax = INT32_MAX,
                                              int depth = 16,
                                              const std::unordered_map<brass::verify::BVNodeId, brass::verify::BVInterval>* refined = nullptr);

brass::verify::BVNodeId evalFloatFloorSymbolic(brass::verify::BVContext& ctx,
                                               brass::verify::BVNodeId a);

brass::verify::BVNodeId evalFloatCeilSymbolic(brass::verify::BVContext& ctx,
                                              brass::verify::BVNodeId a);

brass::verify::BVNodeId evalFloatTruncSymbolic(brass::verify::BVContext& ctx,
                                               brass::verify::BVNodeId a);

brass::verify::BVNodeId evalFloatRoundSymbolic(brass::verify::BVContext& ctx,
                                               brass::verify::BVNodeId a);

brass::verify::BVNodeId evalFloatPowSymbolic(brass::verify::BVContext& ctx,
                                             brass::verify::BVNodeId base64,
                                             brass::verify::BVNodeId exp64,
                                             bool& ok);

bool evalFloatBinaryOpSymbolic(brass::verify::BVContext& ctx,
                               il::Op op,
                               brass::verify::BVNodeId lhs,
                               brass::verify::BVNodeId rhs,
                               brass::verify::BVNodeId& outVal,
                               std::string* outReason = nullptr);

// A global of the language's (Math, Object, globalThis, ...).
bool isBuiltinGlobalName(const std::string& g);
bool tryEvalGlobalPropGetSymbolic(brass::verify::BVContext& ctx,
                                  const std::string& globalName,
                                  const std::string& key,
                                  bool floatMode,
                                  brass::verify::BVNodeId& outVal,
                                  bool& outIsMethodRef,
                                  std::string* outReason = nullptr);

}  // namespace bronze::check
