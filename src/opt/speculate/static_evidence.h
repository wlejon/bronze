#pragma once

// STATIC EVIDENCE: conservative profile-free speculation for standalone AOT
// builds (`bronze build` without `--feedback-in` or `--harvest-out`).
//
// Only loop-bearing numeric/TypedArray kernels (plus small single-target
// helpers they call from inside loops, capped per module) are eligible, and
// every planned site still emits its full sound guards in S so any runtime
// disagreement leaves cleanly to G or falls back to a cold generic arm.

#include <cmath>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "il/il.h"
#include "opt/speculate/evidence.h"

namespace bronze::opt::speculate {

inline constexpr int32_t kNoViewKind = -2;

class StaticEvidence {
public:
    explicit StaticEvidence(const il::Module& module, uint32_t maxKernels = 0,
                            bool compactForJit = false, bool allowNonLoopHelpers = false);

    bool isEligible(uint32_t fn) const {
        return fn < eligible_.size() && eligible_[fn] != 0;
    }
    bool hasLoops(uint32_t fn) const {
        return fn < fnHasLoops_.size() && fnHasLoops_[fn] != 0;
    }
    std::set<std::string> provenNumberSlotKeys() const;
    void setNumberKeys(std::set<std::string> keys) { numberKeys_ = std::move(keys); }
    bool hasInstantiatedSiblingSubclasses(uint32_t keyIndex, uint32_t observedCallee) const;
    std::vector<uint32_t> siblingMethodCallees(uint32_t keyIndex, uint32_t observedCallee) const;

    using StaticClassId = uint32_t;
    static constexpr StaticClassId kNoStaticClass = UINT32_MAX;

    struct SmallClassSet {
        static constexpr size_t kMax = 4;
        uint8_t count = 0;
        bool overflow = false;
        StaticClassId ids[kMax] = {};

        bool empty() const { return count == 0 && !overflow; }
        bool usable() const { return count > 0 && !overflow; }
        void add(StaticClassId id) {
            if (overflow || id == kNoStaticClass) return;
            for (uint8_t i = 0; i < count; ++i) {
                if (ids[i] == id) return;
            }
            if (count >= kMax) {
                overflow = true;
                count = 0;
                return;
            }
            ids[count++] = id;
        }
        void merge(const SmallClassSet& other) {
            if (other.overflow) {
                overflow = true;
                count = 0;
                return;
            }
            for (uint8_t i = 0; i < other.count; ++i) add(other.ids[i]);
        }
    };

    enum ValTag : uint8_t {
        TagUnknown = 0,
        TagProvenInt = 1,
        TagProvenDouble = 2,
        TagLikelyNum = 3,
        TagNonNumeric = 4,
    };

    struct FunctionFacts {
        bool hasBigInt = false;
        bool isHelper = false;
        bool calledInLoop = false;
        bool allowAnyBlock = false;
        uint32_t fnIndex = kNoFunction;
        uint32_t blockCount = 0;
        std::vector<il::Type> types;        // by ValueId
        std::vector<uint8_t> inLoop;        // by BlockId
        std::vector<uint8_t> valTag;        // by ValueId (ValTag)
        std::vector<uint8_t> mayBeNonNumeric;  // by ValueId (saw non-numeric arg at a call site)
        std::vector<uint8_t> mayBeNonView;     // by ValueId (saw non-TypedArray concrete arg at a call site)
        std::vector<int32_t> viewKind;      // by ValueId (kNoViewKind or TA kind)
        std::vector<uint8_t> isDenseArray;  // by ValueId
        std::vector<uint8_t> isString;      // by ValueId
        std::vector<int8_t> collectionKind; // by ValueId (-1 or BRONZE_ABI_COLLECTION_*)
        std::vector<uint32_t> knownCallee;  // by ValueId (kNoFunction or fn idx)
        std::vector<int32_t> knownMath;     // by ValueId (-1 or il::Intrinsic)
        std::vector<uint32_t> fromCall;     // by ValueId (kNoFunction or callee fn idx)
        std::vector<SmallClassSet> valClass;   // by ValueId
        std::vector<SmallClassSet> elemClass;  // by ValueId (for arrays of uniform StaticClass)
    };

    FunctionFacts analyzeFunction(uint32_t fnIndex) const;

    std::optional<SitePlan> planArith(const il::Function& fn, const il::Instruction& inst,
                                      const FunctionFacts& facts, BlockId block, uint32_t index) const;
    std::optional<SitePlan> planElem(const il::Function& fn, const il::Instruction& inst,
                                     const FunctionFacts& facts, BlockId block, uint32_t index) const;
    std::optional<SitePlan> planLength(const il::Instruction& inst, const FunctionFacts& facts,
                                       BlockId block, uint32_t index) const;
    std::optional<SitePlan> planCall(const il::Instruction& inst, const FunctionFacts& facts,
                                     BlockId block, uint32_t index) const;
    std::optional<SitePlan> planMethod(const il::Instruction& inst, const FunctionFacts& facts,
                                       BlockId block, uint32_t index) const;
    std::optional<SitePlan> planConstruct(const il::Instruction& inst, const FunctionFacts& facts,
                                          BlockId block, uint32_t index) const;
    std::optional<SitePlan> planPropSlot(const il::Instruction& inst, const FunctionFacts& facts,
                                         bool write, BlockId block, uint32_t index) const;
    bool isCtorThisWrite(uint32_t fnIndex, ValueId recv) const;
    void padOpenMemberCells(SitePlan& plan) const;

    // Shared helpers used across static_evidence.cpp, static_evidence_plan.cpp,
    // and static_evidence_proto.cpp.
    static bool isInt32Constant(double d) {
        return d >= -2147483648.0 && d <= 2147483647.0 &&
               static_cast<double>(static_cast<int32_t>(d)) == d && !(d == 0.0 && std::signbit(d));
    }
    static bool isBitwiseOp(il::Op op);
    static bool isStrictNumericOp(il::Op op);
    static bool isBuiltinMethodName(const std::string& name);
    static void computeModEnvDepths(const il::Function& fn, int32_t entryEnvDepth, std::vector<int32_t>& depths);

private:
    struct EnvSlotFact {
        uint32_t writes = 0;
        uint32_t callee = kNoFunction;
        bool calleeConflict = false;
        int32_t mathIntrinsic = -1;
        bool mathConflict = false;
        int32_t viewKind = kNoViewKind;
        bool viewConflict = false;
        int32_t ctorViewKind = kNoViewKind;
        bool ctorViewConflict = false;
        bool isArray = false;
        bool arrayConflict = false;
        bool isString = false;
        bool stringConflict = false;
        uint8_t numTagMask = 0;  // kTagInt / kTagDouble
        bool nonNum = false;
        bool isBigInt = false;
        SmallClassSet classSet;
    };

    struct StaticClass {
        uint32_t ctorFn = kNoFunction;
        StaticClassId parent = kNoStaticClass;
        uint32_t inlineCap = BRONZE_ABI_OBJ_INLINE_SLOTS;
        std::vector<uint32_t> orderedKeys;
        std::unordered_map<uint32_t, int32_t> fieldSlots;
        std::unordered_map<uint32_t, StaticClassId> fieldChildClass;
        std::unordered_set<uint32_t> fieldIsArray;
        std::unordered_set<uint32_t> extraKeys;
        std::unordered_map<uint32_t, uint32_t> methods;
        std::unordered_map<uint32_t, uint32_t> getters;
        std::unordered_map<uint32_t, uint32_t> setters;
        bool hasSubclasses = false;
        bool hasOpaqueBase = false;
        bool instantiated = false;
        bool closedShape = false;
        std::string protoName;
    };

    struct PropFact {
        uint32_t writes = 0;
        int32_t viewKind = kNoViewKind;
        bool viewConflict = false;
        bool isArray = false;
        bool arrayConflict = false;
        bool protoOrAccessor = false;
        uint8_t numTagMask = 0;  // kTagInt / kTagDouble
        bool nonNum = false;
        bool sawKnownNonNum = false;
        std::vector<std::pair<int32_t, uint32_t>> slotCounts;  // (physicalSlot, count) sorted desc
        bool slotConflict = false;
        SmallClassSet childClass;
        bool childClassConflict = false;
    };

    struct ArgFact {
        uint32_t calls = 0;
        int32_t viewKind = kNoViewKind;
        bool viewConflict = false;
        bool isArray = false;
        bool arrayConflict = false;
        bool isString = false;
        bool stringConflict = false;
        bool sawNonNumeric = false;
        bool sawNonView = false;
        SmallClassSet classSet;
        uint8_t numTag = TagUnknown;
        bool numTagConflict = false;
    };

    struct ClosureEnvSlotFact {
        uint32_t binds = 0;
        int32_t viewKind = kNoViewKind;
        bool viewConflict = false;
        bool isArray = false;
        bool arrayConflict = false;
        uint8_t valTag = TagUnknown;
        bool tagConflict = false;
        uint32_t callee = kNoFunction;
        bool calleeConflict = false;
        SmallClassSet elemClass;
    };

    struct MethodFact {
        std::vector<uint32_t> callees;  // 1 unique module callee
        bool conflict = false;
    };

    int32_t typedArrayKindForName(const std::string& name) const;
    int32_t pinnedIntrinsicForKey(const std::string& globalName, const std::string& key) const;
    uint8_t pinnedAtomicsTag(const std::string& globalName, const std::string& key, size_t argc,
                             int32_t viewKind) const;
    void scanModuleFacts();
    void scanConstructorOwnSlots(const il::Function& fn,
                                 const std::vector<const il::Instruction*>& defs);
    void scanObjectCreateFactories(const il::Function& fn,
                                   const std::vector<const il::Instruction*>& defs);
    void scanProtoMethods();
    void scanConstructorsAndReturns();
    void buildStaticClasses(const std::vector<uint8_t>& mayBeConstructor,
                            const std::vector<uint8_t>& installedAsMethod);
    void populateClassChildFields();
    void populateClassMethods();
    void buildUniqueProtoNameClasses();
    std::unordered_map<uint32_t, uint32_t> resolveCjsEnvCtors() const;
    void finalizeClosedShapes();
    void buildUniqueKeyOwners();
    void refineElemIndexTags(const il::Function& fn,
                             const std::vector<const il::Instruction*>& defs,
                             FunctionFacts& out) const;
    std::string closedShapeName(StaticClassId cid) const;
    StaticClassId uniqueClosedClassForKey(uint32_t keyIndex, int32_t slot) const;
    void propagateStaticClassInFunction(uint32_t fnIndex,
                                        const std::vector<const il::Instruction*>& defs,
                                        const std::vector<int32_t>& depths,
                                        const std::unordered_map<ValueId, std::vector<ValueId>>& phiIn,
                                        FunctionFacts& out) const;
    std::optional<SitePlan> planPropFromClass(const il::Instruction& inst, const FunctionFacts& facts,
                                              bool write, BlockId block, uint32_t index) const;
    std::optional<SitePlan> planMethodFromClass(const il::Instruction& inst, const FunctionFacts& facts,
                                                BlockId block, uint32_t index) const;
    void collectCallTargets(const il::Instruction& inst,
                            const std::vector<const il::Instruction*>& defs,
                            const std::vector<int32_t>& depths,
                            std::vector<uint32_t>& out, uint32_t& specSites) const;
    void selectEligibleFunctions();
    void propagateCallArgFacts();

    const il::Module& module_;
    uint32_t maxKernels_ = 0;
    bool compactForJit_ = false;
    bool allowNonLoopHelpers_ = false;
    std::vector<int32_t> fnEnvDepthToMod_;
    std::unordered_map<uint32_t, EnvSlotFact> envSlots_;
    std::unordered_map<uint32_t, PropFact> propFacts_;
    std::unordered_map<uint32_t, MethodFact> protoMethods_;
    std::unordered_map<uint32_t, MethodFact> protoGetters_;
    std::unordered_map<uint32_t, MethodFact> protoSetters_;
    std::vector<uint8_t> fnHasBigInt_;
    std::vector<uint8_t> fnHasLoops_;
    std::vector<uint8_t> eligible_;
    std::vector<uint8_t> isHelper_;
    std::vector<uint8_t> calledInLoop_;
    std::set<std::string> numberKeys_;
    std::vector<int32_t> fnReturnViewKind_;
    std::vector<uint8_t> fnReturnIsArray_;
    std::vector<uint8_t> fnReturnIsString_;
    std::unordered_map<uint64_t, int32_t> fnReturnObjFieldViews_;     // (fn << 32) | keyIdx
    std::unordered_map<uint64_t, uint32_t> fnReturnObjFieldMethods_;  // (fn << 32) | keyIdx
    std::unordered_map<uint64_t, ArgFact> paramFacts_;              // (fn << 32) | paramIdx
    std::unordered_map<uint64_t, ClosureEnvSlotFact> closureEnvFacts_;  // (calleeFn << 32) | envSlot
    std::vector<StaticClass> staticClasses_;
    std::unordered_map<uint32_t, StaticClassId> ctorToClass_;
    std::unordered_map<uint32_t, StaticClassId> litTemplateToClass_;
    std::unordered_map<uint32_t, StaticClassId> methodOwnerClass_;
    std::vector<SmallClassSet> fnReturnClass_;
    std::vector<uint8_t> fnReturnNumTag_;
    std::vector<uint32_t> fnReturnCallee_;
    std::unordered_map<uint32_t, std::pair<StaticClassId, int32_t>> uniqueKeyOwner_;
    std::unordered_map<std::string, StaticClassId> protoNameUniqueClass_;
};

}  // namespace bronze::opt::speculate
