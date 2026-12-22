#pragma once

#include <climits>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "il/il.h"
#include "modules/resolve.h"

namespace brass::verify {
class BVContext;
using BVNodeId = uint32_t;
}  // namespace brass::verify

namespace bronze::check {

enum class EquivStatus : uint8_t {
    Equivalent,      // Mathematically proven equivalent over all symbolic inputs
    Bounded,         // Proven equivalent for all inputs up to stated bounds
    Counterexample,  // Concrete input assignment found where results, or calls outside, diverge
    Unknown,         // Unbounded loop, external side effect, or solver resource limit

    ProvenEquivalent = Equivalent,
    RefutedWithCounterexample = Counterexample,
};

const char* equivStatusTag(EquivStatus status);

struct ProofBounds {
    uint32_t maxLoopIterations = 0;
    uint32_t maxArrayLength = 0;
    uint32_t maxStringLength = 0;

    bool hasBounds() const {
        return maxLoopIterations > 0 || maxArrayLength > 0 || maxStringLength > 0;
    }
};

struct FunctionEquivResult {
    std::string name;
    std::vector<std::string> paramNames;
    EquivStatus status = EquivStatus::Unknown;
    std::vector<int64_t> counterexampleArgs;
    int64_t oldReturnValue = 0;
    int64_t newReturnValue = 0;
    std::string detail;
    // A counterexample where the versions make different calls outside the
    // module (on those arguments, whatever the calls return): what differs
    // ("old calls f where new calls g"). Rendered instead of the results.
    std::string callsDiffer;
    bool oldThrows = false;
    bool newThrows = false;
    ProofBounds bounds;
    // The arguments and return values are the bits of IEEE-754 doubles (the
    // functions were compared over floats), not integers.
    bool floatValues = false;
    // The counterexample's aliasing: per parameter, the object it is
    // ("this" or another parameter's name), or "" for its own. Empty when no
    // two objects are the same.
    std::vector<std::string> sameObjectAs;
    // The counterexample's objects that are one object, each group by name
    // ({"this", "v"}, {"this.p", "a"}). Empty when every object is its own.
    std::vector<std::vector<std::string>> sameObjects;
    // Under `changedOnly`: the function's own IL is the same in both
    // versions, and it was compared because a function it calls changed.
    bool calleeChangedOnly = false;
    // Per counterexample argument, 2 where it is undefined and 3 where it is
    // null (its value then unused); empty or 0 where it is the number.
    std::vector<uint8_t> argKinds;
    // What the replay returned, where not a number: 1 a boolean (the value
    // 0 or 1), 2 undefined, 3 null.
    uint8_t oldReturnKind = 0;
    uint8_t newReturnKind = 0;
    bool proofCertified = false;
    std::string proofCertKind;
    // The module functions (by index, the same in both versions where the
    // pair is proven) whose values reach what was compared: returned, left
    // in a field, given to a call outside. A proof is one of the pair only
    // where those functions are equivalent too (proveModuleEquiv).
    std::vector<uint32_t> functionValues;
};

struct ProveEquivReport {
    std::vector<FunctionEquivResult> functions;
    // With `changedOnly`: the functions in both modules left out as unchanged.
    std::vector<std::string> unchanged;
    // Old functions with no counterpart: among same-named siblings of one
    // place, a run of changed ones whose count differs between the versions
    // (one added or removed there), or none of that name and place left.
    std::vector<std::string> unpaired;

    bool empty() const { return functions.empty() && unchanged.empty() && unpaired.empty(); }
    bool allEquivalent() const;
    bool hasCounterexample() const;

    std::string renderText() const;
    std::string renderJson() const;
};

struct EquivReport {
    EquivStatus status = EquivStatus::Unknown;
    std::string fnName;
    int32_t domainMin = INT32_MIN;
    int32_t domainMax = INT32_MAX;
    int64_t counterexampleInput = 0;
    std::vector<int64_t> counterexampleArgs;
    int64_t expectedOutput = 0;
    int64_t actualOutput = 0;
    bool floatValues = false;   // as FunctionEquivResult::floatValues
    // As FunctionEquivResult::callsDiffer: the counterexample is in the calls
    // outside the versions make, not in expectedOutput / actualOutput.
    std::string callsDiffer;
    int64_t encodedIntermediate = 0;
    std::string detail;
    ProofBounds bounds;
    bool proofCertified = false;
    std::string proofCertKind;
    std::vector<FunctionEquivResult> functions;

    bool isEquivalent() const { return status == EquivStatus::Equivalent; }
    bool isBounded() const { return status == EquivStatus::Bounded; }
    bool allEquivalent() const { return status == EquivStatus::Equivalent; }
    bool hasCounterexample() const { return status == EquivStatus::Counterexample; }
};

class SymbolicHeapTable;
struct SymbolicHeapState;

// Internal lowering helper shared across prove_equiv translation units.
bool lowerSingleSourceForEquiv(std::string_view src,
                               std::string_view virtualName,
                               il::Module& outMod,
                               std::string* errorOut = nullptr);

// The bro-facing checkers analyse a function's SOURCE, recompiled on its own,
// never its closure: a name the function captures from its enclosing scope
// arrives here unresolved (`name.resolve`), with no value the proof could
// use. Returns "" when no function of `mod` reads such a name, otherwise the
// reason naming the first one, for the caller to refuse with.
std::string freeVariableReason(const il::Module& mod);

// Symbolically lowers `fn` in `mod` into `ctx` for `argNodes` and returns its
// symbolic return expression node in `outRetNode`; `outRetKind` gets its JS
// kind, a 2-bit node: 0 number, 1 boolean, 2 undefined or null.
bool evalIlFunctionSymbolic(brass::verify::BVContext& ctx,
                            const il::Module& mod,
                            const il::Function& fn,
                            const std::vector<brass::verify::BVNodeId>& argNodes,
                            bool strictJs32Bitwise,
                            brass::verify::BVNodeId* outRetNode,
                            std::string* outReason = nullptr,
                            SymbolicHeapTable* sharedHeapTable = nullptr,
                            SymbolicHeapState* outFinalHeap = nullptr,
                            bool* outHitLoopUnrollBound = nullptr,
                            brass::verify::BVNodeId* outThrewNode = nullptr,
                            brass::verify::BVNodeId* outExceededBoundNode = nullptr,
                            ProofBounds* outBounds = nullptr,
                            brass::verify::BVNodeId* outRetKind = nullptr,
                            // The heap root each source parameter's fields live
                            // under ("this" for one that is the receiver, another
                            // parameter's "arg_<j>" for one aliasing it); null or
                            // an empty entry is the parameter's own "arg_<i>".
                            const std::vector<std::string>* argRootPaths = nullptr,
                            // Field paths that are another object from the
                            // start ("this.p" -> "arg_0"; a path to itself
                            // makes the field's value that object's token).
                            const std::map<std::string, std::string>* seedAliases = nullptr,
                            // Each parameter's kind node (number, undefined,
                            // null); null or a short vector leaves the rest numbers.
                            const std::vector<brass::verify::BVNodeId>* argKinds = nullptr,
                            // With argKinds: where an undefined parameter is
                            // used for its value (SymbolicIlBuilder::undefUse).
                            brass::verify::BVNodeId* outUndefUse = nullptr);

// Symbolically compares a single pair of IL functions via Brass bitvector SMT.
FunctionEquivResult compareIlFunctionPair(const il::Module& oldMod,
                                          const il::Function& oldFn,
                                          const il::Module& newMod,
                                          const il::Function& newFn,
                                          bool strictJs32Bitwise = false,
                                          int32_t domainMin = INT32_MIN,
                                          int32_t domainMax = INT32_MAX);

// Proves equivalence of a single-loop function vs. a closed-form function (or
// two single-loop functions) over unbounded symbolic trip counts in
// `[domainMin, domainMax]` via k-induction over `brass::verify::BVContext`.
FunctionEquivResult compareIlLoopFunctionPairInductive(const il::Module& oldMod,
                                                       const il::Function& oldFn,
                                                       const il::Module& newMod,
                                                       const il::Function& newFn,
                                                       bool strictJs32Bitwise = false,
                                                       int32_t domainMin = 0,
                                                       int32_t domainMax = 46340);

// Parses and lowers `loopSrc` and `closedFormSrc`, and runs inductive loop
// equivalence verification over `[domainMin, domainMax]`.
EquivReport proveLoopClosedFormInductive(std::string_view loopSrc,
                                         std::string_view closedFormSrc,
                                         int32_t domainMin = 0,
                                         int32_t domainMax = 46340,
                                         std::string* errorOut = nullptr);

// Symbolically compares matching functions in `oldMod` and `newMod` by encoding
// both into a shared Brass bitvector SMT context (`brass::verify::BVContext`)
// and invoking CDCL bit-blasting (`brass::verify::solve_nonzero`) plus MIR
// equivalence verification (`brass::verify::verify_mir_equivalence`).
// `changedOnly` compares only the functions that changed: a function is
// unchanged when its IL is the same in both modules, as is that of every
// function of the module it calls (by index or by a method name the module
// defines), transitively. Module-level code is not part of this: a function
// reading a module variable whose initial value changed counts as unchanged.
ProveEquivReport proveModuleEquiv(const il::Module& oldMod,
                                  const il::Module& newMod,
                                  const std::string& fnFilter = "",
                                  bool changedOnly = false);

// Parses, infers, and lowers two in-memory JS source strings (`oldSrc`,
// `newSrc`) and proves equivalence of their exported/top-level functions.
ProveEquivReport proveSourceEquiv(std::string_view oldSrc,
                                  std::string_view newSrc,
                                  const std::string& fnFilter = "",
                                  std::string* errorOut = nullptr);

// Proves equivalence of two JS functions under exact 32-bit ECMAScript bitwise
// semantics over inputs constrained to `[domainMin, domainMax]`.
EquivReport proveSourceEquivalent(std::string_view oldSrc,
                                  std::string_view newSrc,
                                  std::string_view fnFilter = "",
                                  int32_t domainMin = INT32_MIN,
                                  int32_t domainMax = INT32_MAX,
                                  std::string* errorOut = nullptr);

// Compiles a JS module containing both `encodeFnName(x)` and `decodeFnName(y)`,
// symbolically composes `decode(encode(x))` over 32-bit bitvectors constrained
// to `[domainMin, domainMax]`, and uses `brass::verify::BVSolver` to either
// mathematically prove `decode(encode(x)) === x` for all `x` in the domain or
// refute it with a concrete counterexample `x`.
EquivReport proveRoundTripSource(std::string_view source,
                                 std::string_view encodeFnName,
                                 std::string_view decodeFnName,
                                 int32_t domainMin = INT32_MIN,
                                 int32_t domainMax = INT32_MAX,
                                 std::string* errorOut = nullptr);

// CLI entry point for `bronze prove-equiv <old.js> <new.js> [--fn <name>] [--json]`.
// Returns 0 when all compared functions are proven EQUIVALENT, 1 when a
// COUNTEREXAMPLE or error is found, and 2 when any function is UNKNOWN without
// counterexamples.
int runProveEquiv(const std::string& oldPath,
                  const std::string& newPath,
                  const std::string& fnFilter = "",
                  bool jsonOutput = false,
                  std::ostream& out = std::cout,
                  std::ostream& err = std::cerr,
                  const std::vector<modules::ModuleRoot>& moduleRoots = {},
                  const std::string& importMapPath = {},
                  bool changedOnly = false);

}  // namespace bronze::check
