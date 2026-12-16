#pragma once

#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "opt/core/cfg.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <verify/bv_solver.hpp>

namespace bronze::check {

// The refusals of SymbolicHeapTable::numericParams() mode.
inline constexpr const char* kNumberToStringReason =
    "string conversion of a number (String(x), a template literal) is not modelled";
inline constexpr const char* kNumberConcatReason =
    "string concatenation with a number is not modelled";

inline constexpr uint32_t kMaxBlockSteps = 240;
inline constexpr uint32_t kMaxTotalBlockVisits = 16384;
inline constexpr uint32_t kMaxInlineDepth = 6;
inline constexpr uint32_t kMaxModuleInitSteps = 12000;
inline constexpr uint32_t kMaxModuleInitVisits = 24000;
// How deeply evalBlockPath's calls (one per path followed on) nest, and the
// stack a symbolic evaluation runs on (a level takes about 7.5 KB in a
// release build on arm64, a few times that in a debug one; the stack is
// reserved, not committed). Deeper costs minutes on a long module init and
// leaves its terms past what the solver decides.
inline constexpr uint32_t kMaxPathNesting = 600;
inline constexpr std::size_t kSymbolicEvalStack = std::size_t(64) << 20;

// A value's JS kind where the bit-vector alone cannot tell: `true`, `1` and
// (for `undefined` / `null`) `0` share one bit-vector each, yet differ under
// `===`. A kind is a 2-bit node over these constants; a value with no kind
// recorded is a number, and kNoKind marks an outcome that set none.
inline constexpr uint64_t kKindNumber = 0;
inline constexpr uint64_t kKindBool = 1;
inline constexpr uint64_t kKindNullish = 2;  // undefined
inline constexpr uint64_t kKindNull = 3;     // null: nullish too, but not `=== undefined`
inline constexpr uint32_t kKindWidth = 2;
inline constexpr brass::verify::BVNodeId kNoKind = UINT32_MAX;

struct SymState {
    // The kind of each value that is (or, on a merged path, may be) not a
    // number: what keeps `x > 3` from proving equal to `x > 3 ? 1 : 0`.
    std::unordered_map<il::ValueId, brass::verify::BVNodeId> valueKind;
    std::unordered_map<il::ValueId, brass::verify::BVNodeId> values;
    std::unordered_map<uint64_t, brass::verify::BVNodeId> envSlots;
    std::unordered_map<uint32_t, std::string> globalRefs;
    std::unordered_map<uint64_t, std::string> envGlobalRefs;
    std::unordered_map<il::ValueId, std::vector<brass::verify::BVNodeId>> arrayValues;
    std::unordered_map<uint64_t, std::vector<brass::verify::BVNodeId>> envArrays;
    std::unordered_map<il::ValueId, uint32_t> envIds;
    std::unordered_map<uint32_t, uint32_t> envParent;
    // The scope each env of this run is: the function and its env.create.
    std::unordered_map<uint32_t, std::pair<uint32_t, il::ValueId>> envOrigin;
    std::unordered_map<il::ValueId, uint32_t> funcRefs;
    std::unordered_map<il::ValueId, uint32_t> funcEnvs;
    std::unordered_map<uint64_t, uint32_t> envFuncRefs;
    std::unordered_map<uint64_t, uint32_t> envFuncEnvs;
    std::unordered_map<uint32_t, uint32_t> funcCapturedEnvs;
    std::unordered_map<std::string, uint32_t> protoToCtor;
    std::unordered_map<uint32_t, std::string> ctorToProto;
    std::unordered_map<uint32_t, uint32_t> funcOwnerCtor;
    uint32_t moduleCtorIdx = UINT32_MAX;
    std::unordered_map<il::ValueId, uint32_t> ctorOf;
    std::unordered_set<il::ValueId> undefValues;
    // Strings held only as a value, with no sequence to read: a concatenation
    // too long for one, and a merge of two branches' strings. `+` on one is
    // concatenation, never a number's addition.
    std::unordered_set<il::ValueId> hashedStrings;
    std::unordered_set<uint64_t> envUndef;
    // A variable's kind where it is not a number (`let flag = true`).
    std::unordered_map<uint64_t, brass::verify::BVNodeId> envKinds;
    // The first scope this frame made: a scope numbered below it is its
    // caller's (or the module's).
    uint32_t envFloor = 0;
    std::unordered_map<il::BlockId, uint32_t> loopHeaderVisits;
    bool symbolicLoopActive = false;
    uint32_t nextEnvId = 1;
    bool isConstructCall = false;
    // This frame's receiver (`this`): a method is called on an object, so
    // its sloppy-mode `is.object this` holds. il::kNoValue for none.
    il::ValueId receiverId = il::kNoValue;
    brass::verify::BVNodeId threwCond = 0;
    // The heap as it was where a path that threw (threwCond) threw: what
    // runs after on the others does not change what a throw leaves.
    std::shared_ptr<const SymbolicHeapState> throwHeap;
    brass::verify::BVNodeId exceededCond = 0;
    // The branches taken to here (0: none), as far as kept: what the check
    // of an undefined parameter's uses (undefUse) is under.
    brass::verify::BVNodeId pathCond = 0;
    // `typeof x` results only compared with strings: the x each is of.
    std::unordered_map<il::ValueId, il::ValueId> typeofOf;
    SymbolicHeapState heap;
};

struct SymEvalOutcome {
    bool supported = true;
    std::string unsupportedReason;
    bool hasReturn = false;
    brass::verify::BVNodeId returnVal = 0;
    SymbolicHeapState finalHeap;
    std::string returnObjPath;
    brass::verify::BVNodeId threwNode = 0;
    brass::verify::BVNodeId exceededBoundNode = 0;
    uint32_t returnFuncRef = UINT32_MAX;
    uint32_t returnFuncEnv = 0;
    uint32_t returnCtorOf = UINT32_MAX;
    std::string returnGlobalRef;
    std::vector<brass::verify::BVNodeId> returnArray;
    brass::verify::BVNodeId returnKind = kNoKind;
};

class SymbolicIlBuilder {
public:
    SymbolicIlBuilder(brass::verify::BVContext& ctx,
                      const il::Module& mod,
                      bool strictJs32Bitwise = false,
                      SymbolicHeapTable* sharedHeapTable = nullptr);

    SymEvalOutcome evalFunction(const il::Function& fn,
                                const std::vector<brass::verify::BVNodeId>& argNodes,
                                uint32_t inlineDepth = 0,
                                const SymbolicHeapState* callerHeap = nullptr,
                                const std::string& thisPath = "this",
                                const std::vector<std::string>* callerArgPaths = nullptr,
                                uint32_t callerEnvId = 0,
                                const std::vector<bool>* callerUndefArgs = nullptr,
                                bool isConstructCall = false,
                                uint32_t callerThisCtor = UINT32_MAX,
                                const std::vector<uint32_t>* callerArgCtors = nullptr,
                                SymState* callerEnvState = nullptr,
                                // Each argument's kind (a boolean, null, ...),
                                // where it is not a number.
                                const std::vector<brass::verify::BVNodeId>* argKinds = nullptr);

    // Object paths that are another object from the start (`this.p` is
    // `arg_0`): seeded into the top-level frame's heap aliases.
    void setSeedAliases(const std::map<std::string, std::string>& seeds) { seedAliases_ = seeds; }
    bool hitLoopUnrollBound() const { return hitLoopUnrollBound_; }
    // Where a parameter whose kind is given may be undefined: when, on the
    // paths taken, it is used for its value (arithmetic, a comparison of
    // order, truthiness, a field read), where JS has NaN or a TypeError and
    // the bits are any int32. 0 when never.
    brass::verify::BVNodeId undefUse() const { return undefUse_; }
    // A final heap without the fields of module init's objects the function
    // left as init did: what it changes in them is compared, not what init did.
    void dropUnchangedModuleFields(SymbolicHeapState& h) const;
    ProofBounds boundsUsed() const { return {maxLoopBoundUsed_, maxArrayBoundUsed_, maxStringBoundUsed_}; }

private:
    brass::verify::BVContext& ctx_;
    const il::Module& mod_;
    bool strictJs32Bitwise_ = false;
    bool floatMode_ = false;
    SymbolicHeapTable ownedHeapTable_;
    SymbolicHeapTable& heapTable_;
    brass::verify::BVNodeId zero1_ = 0;
    brass::verify::BVNodeId one1_ = 0;
    brass::verify::BVNodeId zero64_ = 0;
    brass::verify::BVNodeId one64_ = 0;
    brass::verify::BVNodeId f64One_ = 0;
    brass::verify::BVNodeId allOnes64_ = 0;
    uint32_t totalVisits_ = 0;
    bool hitLoopUnrollBound_ = false;
    std::map<std::string, std::string> seedAliases_;
    uint32_t maxLoopBoundUsed_ = 0;
    uint32_t maxArrayBoundUsed_ = 0;
    uint32_t maxStringBoundUsed_ = 0;
    bool inModuleInit_ = false;
    // The first scope the function under proof made: a variable in one
    // below it (the module's, or one it was handed a closure over) outlives
    // the call, and is compared in what each version leaves.
    uint32_t topEnvFloor_ = 0;
    bool trackUndefUse_ = false;
    // The kinds of the parameters that may be undefined, and whether a kind
    // node depends on one (a kind from a call outside the module does not).
    std::unordered_set<brass::verify::BVNodeId> argKindNodes_;
    std::unordered_map<brass::verify::BVNodeId, bool> dependsOnArgKind_;
    bool dependsOnArgKind(brass::verify::BVNodeId n, int depth = 0);
    brass::verify::BVNodeId undefUse_ = 0;
    void noteUndefUses(const il::Instruction& inst, const SymState& st);
    // `typeof` / `typeof.is` of inst.operands[0] into inst.result; why not, or "".
    // Where a value given to the function (a parameter, a field of one) came
    // from, as a constant naming it; 0 for any other value.
    brass::verify::BVNodeId givenValueSite(const il::Function& fn, const SymState& state, il::ValueId v,
                                           uint32_t inlineDepth);
    std::string evalTypeOfInst(const il::Function& fn, const il::Instruction& inst, SymState& state,
                               uint32_t inlineDepth);
    // The string a value is boxed from (`box.str k`), else null.
    const std::string* stringLiteralOf(const il::Function& fn, il::ValueId v) const;
    // Whether every use of v is a comparison with such a string.
    bool typeofOnlyCompared(const il::Function& fn, il::ValueId v) const;
    brass::verify::BVNodeId conj(brass::verify::BVNodeId pc, brass::verify::BVNodeId c);
    // A throw where `threw` holds (and none before), leaving heapAt.
    void noteThrow(SymState& st, brass::verify::BVNodeId threw, const SymbolicHeapState& heapAt);
    // The heap a frame leaves: as at the throw where it threw.
    SymbolicHeapState leftHeap(SymState& st);
    // Where a function made over a scope of this (top-level) run leaves it,
    // what the run's variables hold is written as compared fields.
    void exposeClosureScopes(SymState& st, brass::verify::BVNodeId ret, uint32_t retFnEnv);
    // An object a captured input holds (a variable of the function that made
    // this one): its path, and why a read of a field of `recv` (if it is
    // one) is refused: after a field of another object is set (they may be
    // one object), or after one of its own is.
    bool isCapturedPath(SymState& st, const std::string& path);
    std::string capturedReadRefusal(SymState& st, il::ValueId recv);
    // Where a variable's value is kept in the heap: `__env<scope>.<slot>`,
    // `__local_env…` for a scope the call made.
    std::string envPath(uint64_t key) const;
    SymState moduleState_;

    void initModuleState();
    uint64_t resolveEnvSlotKey(const SymState& st, il::ValueId envVal, uint32_t depth, uint32_t index) const;
    // A function made by another function, not by the module as it ran: its
    // environment is that function's scopes (whose variables are not known
    // here, foreignEnvs_) down to the scope the module gave the outermost.
    // Returns the env id of its own scope.
    uint32_t foreignEnvChain(SymState& st, uint32_t fnIdx, int guard = 0);
    // Function index -> (the function that makes it, the scopes between the
    // made function's and its maker's own); UINT32_MAX hops where it is made
    // in more than one way or the count is not plain.
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> creatorHops_;
    // The maker's scopes (env.create results) the made function's
    // environment lies in, innermost first.
    std::map<uint32_t, std::vector<il::ValueId>> creatorScopes_;
    bool creatorHopsBuilt_ = false;
    std::set<uint32_t> foreignEnvs_;
    // A foreign env id -> its distance from the function's own environment.
    std::map<uint32_t, uint32_t> foreignDepth_;
    // A captured input's value -> where it came from (givenValueSite's site).
    std::map<brass::verify::BVNodeId, brass::verify::BVNodeId> capturedSite_;
    // What a captured input is read after: the call outside that last ran a
    // function of the module that may set a variable (0 before any).
    brass::verify::BVNodeId capturedEpoch_ = 0;
    // Whether running function `fn` may set a variable of a scope it did not
    // make (itself, a function it calls, or one it makes and hands on).
    bool mayWriteOuterVariable(uint32_t fn);
    std::map<uint32_t, bool> mayWriteOuter_;
    // A foreign env id -> (the function, the env.create of it) it stands for.
    std::map<uint32_t, std::pair<uint32_t, il::ValueId>> foreignScope_;
    // A maker's slot set once, to a function it makes, and by nothing else:
    // (maker, scope, slot) -> (function, the scope it is made in).
    struct SlotFunction {
        uint32_t fn;              // the function it holds
        il::ValueId madeIn;       // the maker's scope it is made in
        il::BlockId setBlock;     // where the maker sets it
        size_t setPos;
    };
    std::map<std::tuple<uint32_t, il::ValueId, uint32_t>, SlotFunction> slotFunctions_;
    // Slots set once in the module, by the function whose scope they are:
    // no other function sets them.
    std::set<std::tuple<uint32_t, il::ValueId, uint32_t>> slotsSetOnceByMaker_;
    // Builds creatorHops_, creatorScopes_, slotFunctions_ and
    // slotsSetOnceByMaker_ (once).
    void buildScopeTables();
    // Module init was not followed to its end (a limit, an unsupported step,
    // or no entry): a module variable it did not reach is not known.
    bool moduleInitPartial_ = false;
    std::string moduleInitStop_;   // where it stopped
    bool initStoppedShort_ = false;   // init ran, and stopped before its end
    // A value module init could not work out: one of this version's own (no
    // other run's), so nothing read from it is taken for the other's.
    std::string initTag_;
    uint64_t initGuesses_ = 0;
    brass::verify::BVNodeId initGuess(il::ValueId id) {
        return ctx_.make_uf(initTag_ + "guess", {ctx_.make_const(id, 64), ctx_.make_const(initGuesses_++, 64)}, 64);
    }
    // The same, of any type (its kind this version's own too).
    void initGuessInto(SymState& st, il::ValueId id) {
        if (id == il::kNoValue) return;
        const auto site = ctx_.make_const(initGuesses_++, 64);
        st.values[id] = ctx_.make_uf(initTag_ + "guess", {ctx_.make_const(id, 64), site}, 64);
        st.valueKind[id] = ctx_.make_uf(initTag_ + "guesskind", {ctx_.make_const(id, 64), site}, kKindWidth);
        st.undefValues.erase(id);
    }
    // Init went past what it could not follow (a field it could not set, a
    // call it could not make): what it leaves is not known (see initModuleState).
    void initSkipped(const SymState& st, const std::string& why) {
        moduleInitPartial_ = true;
        if (moduleInitStop_.empty()) moduleInitStop_ = why;
        if (!initSetBeforeSkip_) {
            // The variables set by then: one set once after it may have been
            // set from what it changed.
            std::set<uint64_t> set;
            for (const auto& [k, v] : st.envSlots) set.insert(k);
            for (const auto& [k, v] : st.envFuncRefs) set.insert(k);
            for (const auto& [k, v] : st.envArrays) set.insert(k);
            for (const auto& [k, v] : st.envGlobalRefs) set.insert(k);
            for (uint64_t k : st.envUndef) set.insert(k);
            for (const auto& [k, p] : st.heap.envObjPaths) set.insert(k);
            initSetBeforeSkip_ = std::move(set);
        }
    }
    std::optional<std::set<uint64_t>> initSetBeforeSkip_;
    // Init stopped where it was (a limit, an operation it refuses): not even
    // a variable it sets once is known to hold what it will.
    bool initHalted_ = false;
    uint32_t pathNesting_ = 0;   // evalBlockPath calls now open
    // Objects (paths) init changed in a way not followed, and which of their
    // names ("*": any): an accessor Object.defineProperty made, a prototype
    // set. A function touching one of those is not decided.
    std::map<std::string, std::set<std::string>> initChangedNames_;
    // Objects init froze, sealed or made not extensible: reads are as before,
    // a set, a delete or a builtin given one is not decided.
    std::set<std::string> initFrozen_;
    std::map<std::string, uint32_t> initDefs_;   // how many each has had
    bool touchesInitChanged(const SymState& st, const il::Instruction& inst) const;
    // The characters of a string whose every one is known.
    bool knownString(const SymState& st, il::ValueId v, std::string& out) const;
    // Objects from outside this run made, in order (init's empty collections,
    // regex literals): the n-th of one version is the n-th of the other.
    uint64_t freshHostObjects_ = 0;
    std::unordered_map<const il::Function*, uint32_t> fnIndex_;   // a function of mod_ → its index
    std::set<uint32_t> funcReferenced_;   // func.ref'd: made other than by create.func
    std::map<uint32_t, std::unique_ptr<opt::DomTree>> makerDoms_;
    std::map<uint32_t, std::unique_ptr<opt::Cfg>> makerCfgs_;
    // The function made directly by `c` that `r` is made under (r itself
    // where c makes it); UINT32_MAX where that is not plain.
    uint32_t ancestorMadeBy(uint32_t r, uint32_t c) const;
    // Whether every place `c` makes `a` comes after `c` sets the slot.
    bool madeAfterSet(uint32_t c, uint32_t a, const SlotFunction& sf);
    brass::verify::BVNodeId getVal(const SymState& st, il::ValueId v) const;
    brass::verify::BVNodeId toBool1(brass::verify::BVNodeId node);
    brass::verify::BVNodeId toBV64(brass::verify::BVNodeId node);
    brass::verify::BVNodeId toSInt32In64(brass::verify::BVNodeId node);
    brass::verify::BVNodeId kindConst(uint64_t kind) const;
    brass::verify::BVNodeId kindOf(const SymState& st, il::ValueId v) const;
    // kindOf, where a value known nullish with no kind of its own (a missing
    // argument or field) is undefined.
    brass::verify::BVNodeId effKind(const SymState& st, il::ValueId v) const;
    // A field's kind kept with its value: what `val` is, stored at
    // `recv`.`key`; and read back into `result`.
    void storeKind(SymState& st, il::ValueId recv, const std::string& key, il::ValueId val);
    void loadKind(SymState& st, il::ValueId recv, const std::string& key, il::ValueId result);
    void loadKindHere(SymState& st, il::ValueId recv, const std::string& key, il::ValueId result);
    // Whether an element of the object at `base` was written at an unknown
    // index with a kind of its own (its `[@idx]` entry in writeKinds).
    bool hasSymbolicKinds(const SymState& st, const std::string& base) const;
    // The kind at `idx` of the object at `base`: that of an element written
    // at an unknown index it is, else `otherwise`.
    brass::verify::BVNodeId symbolicKindsAt(const SymState& st, const std::string& base,
                                            brass::verify::BVNodeId idx, brass::verify::BVNodeId otherwise);
    // 1-bit: `kind` is undefined or null.
    brass::verify::BVNodeId nullishKind(brass::verify::BVNodeId kind);
    void setKind(SymState& st, il::ValueId v, brass::verify::BVNodeId kind) const;
    brass::verify::BVNodeId returnKindOf(const SymEvalOutcome& out) const;
    brass::verify::BVNodeId mergeKinds(brass::verify::BVNodeId cond,
                                       brass::verify::BVNodeId tKind,
                                       brass::verify::BVNodeId fKind);
    void applyEdgeArgsInPlace(const il::Function& fn, const il::BlockTarget& edge, SymState& state);
    void saveModuleInitSnapshot(const SymState& state);

    SymEvalOutcome invokeCallee(const il::Function& callee,
                                const il::Instruction& inst,
                                size_t startOp,
                                const std::string& thisPath,
                                uint32_t envId,
                                uint32_t inlineDepth,
                                SymState& state,
                                bool writeScalarRet = true,
                                bool isConstructCall = false);

    bool tryEvalGlobalCall(const std::string& gName,
                           const std::string& method,
                           const il::Instruction& inst,
                           SymState& state,
                           std::string& outErr);

    SymEvalOutcome evalGlobalGetOp(const il::Instruction& inst, SymState& state);

    // Pure side-effect-free local CFG diamond merger (collapses short-circuit chains into SSA ITEs)
    bool tryMergeLocalDiamond(const il::Function& fn,
                              il::BlockId curBlkId,
                              const il::Instruction& branchInst,
                              brass::verify::BVNodeId condNode,
                              uint32_t steps,
                              uint32_t inlineDepth,
                              SymState& state,
                              il::BlockId& outJoinBlk);
    bool tryMergeInitDiamond(const il::Function& fn,
                             il::BlockId curBlkId,
                             const il::Instruction& branchInst,
                             brass::verify::BVNodeId condNode,
                             uint32_t steps,
                             uint32_t inlineDepth,
                             SymState& state,
                             il::BlockId& outJoinBlk);
    // A call outside the module (SymbolicHeapTable::opaqueCalls): `name`
    // keys its functions, `method` is the name a module function would have
    // (a call by a name the module defines is refused with `refusal`), and
    // `operands` are its receiver and arguments; `callee`, when not
    // kNoValue, is the function value called.
    SymEvalOutcome evalOpaqueCall(const il::Instruction& inst,
                                  const std::string& name,
                                  const std::string& method,
                                  il::ValueId callee,
                                  const std::vector<il::ValueId>& operands,
                                  SymState& state,
                                  const std::string& refusal,
                                  bool pure = false,  // a builtin of its arguments alone
                                  bool hostMethod = false);  // not the module's function of its name
    // A set of a field of an object from outside (`bro.mesh.Mesh = Mesh`,
    // `globalThis.X = x`; not a builtin's): a call outside, given the value
    // (and the index), named for where it sets. False where not followed.
    bool setOutside(const il::Instruction& inst, const std::string& gPath, const std::string& key,
                    const std::vector<il::ValueId>& given, SymState& state);
    // The value of a global read (`foo`, `bro.x`) where calls or sets outside
    // were made before: the world's, not one fixed value (a builtin's stays).
    void globalValueInWorld(SymState& state, il::ValueId result, const std::string& path);
    // Whether `gPath.method` can only be the host's: the module never gives
    // the global gPath is rooted at to anything (a call, a field, a return)
    // nor sets `method` on an object rooted there, so no function of the
    // module can have been put where the call finds it.
    bool hostOwnsMethod(const std::string& gPath, const std::string& method);
    bool hostRootsScanned_ = false;
    std::map<std::string, brass::verify::BVNodeId> moduleInitFields_;
    std::map<std::string, brass::verify::BVNodeId> moduleInitFieldKinds_;
    std::unordered_set<std::string> taintedGlobalPaths_;
    // Whether `n` is (on some path) the result of a call outside the module:
    // a value of no known type, which only a few operations may use.
    bool isOpaqueResult(brass::verify::BVNodeId n, int depth = 0) const;
    // Whether `n` is (on some path) a field read after a call outside
    // (SymbolicHeapTable::havocField): what the host may have left there.
    bool leftByCall(brass::verify::BVNodeId n, int depth = 0) const;
    // Such a result on every path (not one of the module's objects on some):
    // what is done to it is done outside.
    bool isOnlyOpaqueResult(brass::verify::BVNodeId n, int depth = 0) const;
    bool anyOpaqueOperand(const il::Instruction& inst, size_t from, const SymState& state) const;
    // A comparison, a nullish test or a field read on such a result, made an
    // uninterpreted value of its operands (`== null` exactly: its kind is
    // nullish). False when `inst` is not one of them or has no such operand.
    bool evalOnOpaque(const il::Instruction& inst, SymState& state);
    // An operation or builtin `name` that reads such a result (made a number
    // or a string, or its fields read: valueOf, toString, getters) and
    // changes nothing: an uninterpreted value of the operands and of the
    // calls outside made before it, which may throw. False (nothing done)
    // when an operand is a function or one of the module's own objects,
    // which it could call back into or read.
    // `resultKind` is the kind it makes where it does not throw, when that
    // is known (a number or a boolean), else -1.
    bool evalOpaqueRead(const il::Instruction& inst, const std::string& name,
                        const std::vector<il::ValueId>& operands, SymState& state, int resultKind = -1);
    // `x instanceof C` where x is not one of the module's own objects: an
    // uninterpreted boolean of x, C and the calls outside made before it.
    void evalInstanceOfUnknown(const il::Instruction& inst, SymState& state);
    // Why `inst` may not use the result of such a call it is given, or empty.
    std::string opaqueUseRefusal(const il::Instruction& inst, const SymState& state) const;
    SymEvalOutcome evalConstructOp(const il::Instruction& inst, uint32_t inlineDepth, SymState& state);
    SymEvalOutcome evalMethodCallOp(const il::Instruction& inst, uint32_t inlineDepth, SymState& state);
    SymEvalOutcome evalDynamicCallOp(const il::Instruction& inst, uint32_t inlineDepth, SymState& state);
    SymEvalOutcome evalDirectCallOp(const il::Instruction& inst, uint32_t inlineDepth, SymState& state);

    void loadBoundedSeq(SymState& state, il::ValueId valId, bool asString, BoundedSeq& outSeq);
    void storeBoundedSeqToNewLocal(SymState& state, il::ValueId resultId, const BoundedSeq& seq);
    void storeBoundedSeqInPlace(SymState& state, il::ValueId recvId, const std::string& path, const BoundedSeq& seq);
    void evalBoxStringLiteral(const std::string& lit, il::ValueId resultId, SymState& state);
    void evalStringConcatOp(il::ValueId lhsId, il::ValueId rhsId, il::ValueId resultId, SymState& state);
    void evalArraySpreadOp(const il::Instruction& inst, SymState& state);
    SymEvalOutcome evalCallSpreadOp(const il::Instruction& inst, bool isMethodSpread, SymState& state);
    bool tryEvalSeqMethodCallOp(const std::string& method,
                                const il::Instruction& inst,
                                SymState& state,
                                SymEvalOutcome& outOutcome);
    void canonicalizeSeqReturn(il::ValueId retOpId,
                               SymState& state,
                               std::string& retPath,
                               brass::verify::BVNodeId& ret);

    enum class InstStep { NotHandled, Continue, Return };
    InstStep evalPropOrConstInst(const il::Function& fn,
                                 const il::Instruction& inst,
                                 SymState& state,
                                 uint32_t inlineDepth,
                                 SymEvalOutcome& out);
    InstStep evalElemEnvOrCallInst(const il::Function& fn,
                                   const il::Instruction& inst,
                                   SymState& state,
                                   uint32_t inlineDepth,
                                   SymEvalOutcome& out);

    SymEvalOutcome evalBlockPath(const il::Function& fn,
                                 il::BlockId blockId,
                                 SymState state,
                                 uint32_t steps,
                                 uint32_t inlineDepth,
                                 il::BlockId stopAtBlock = il::kNoBlock,
                                 SymState* outStopState = nullptr);
};

}  // namespace bronze::check
