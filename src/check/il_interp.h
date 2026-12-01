#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "check/prove_equiv.h"
#include "il/il.h"

namespace bronze::check {

struct InterpResult {
    bool completed = false;
    bool threw = false;
    bool isString = false;
    bool isUndefined = false;
    bool isNull = false;
    bool isBool = false;
    double returnNum = 0.0;
    int64_t returnI64 = 0;
    std::string returnStr;
    std::map<std::string, int64_t> finalHeapWrites;
    // What a field of an object module init made held before the call.
    std::map<std::string, int64_t> initialValues;
    // A written field's kind where it is a boolean, undefined or null.
    std::map<std::string, uint8_t> finalHeapKinds;
    std::string failReason;
};

// Executes `fn` in `mod` concretely on `paramNames` and `argValues` (which may
// include both positional `arg_i` values and initial heap property paths such
// as `this.x` or `arg_0.0`).
InterpResult runIlFunctionConcrete(const il::Module& mod,
                                   const il::Function& fn,
                                   const std::vector<std::string>& paramNames,
                                   const std::vector<int64_t>& argValues,
                                   uint32_t maxSteps = 50000,
                                   bool floatBitArgs = false,
                                   // As evalIlFunctionSymbolic's: a non-empty
                                   // entry makes that parameter the same object
                                   // as the root it names ("this" or "arg_<j>").
                                   const std::vector<std::string>* argRootPaths = nullptr,
                                   // As evalIlFunctionSymbolic's: field paths
                                   // that are another object (or one of their own).
                                   const std::map<std::string, std::string>* seedAliases = nullptr,
                                   // Per parameter, kKindNullish makes it
                                   // undefined and kKindNull null (its value
                                   // unused); anything else, its number.
                                   const std::vector<uint8_t>* argKinds = nullptr);

// Returns true if two completed concrete executions diverge in exception behavior,
// return value, or mutated post-state heap properties.
bool concreteResultsDiverge(const InterpResult& oldRun,
                            const InterpResult& newRun,
                            int64_t* outOldScalar = nullptr,
                            int64_t* outNewScalar = nullptr);

// Replays `res.counterexampleArgs` through `oldFn` and `newFn` in the concrete
// IL interpreter. If both executions complete and do NOT diverge, downgrades
// `res.status` to `EquivStatus::Unknown` with `detail = "prover/replay mismatch"`
// and returns false.
bool verifyCounterexampleWithReplay(const il::Module& oldMod,
                                    const il::Function& oldFn,
                                    const il::Module& newMod,
                                    const il::Function& newFn,
                                    FunctionEquivResult& res,
                                    bool floatBitArgs = false,
                                    const std::vector<std::string>* argRootPaths = nullptr,
                                    const std::map<std::string, std::string>* seedAliases = nullptr);

}  // namespace bronze::check
