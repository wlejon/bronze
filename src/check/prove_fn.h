#pragma once

#include <climits>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "check/synth_tests.h"

namespace bronze::check {

struct ProveOptions {
    int32_t domainMin = INT32_MIN;
    int32_t domainMax = INT32_MAX;
    std::string equivalentToSource;
    std::string inverseFnSource;
    bool synthesizeTests = true;
    bool strictDomNullability = true;
    std::string fnName;
    std::vector<std::string> hostGlobals;
    // The source is a class's (`class C { ... }`), and the function proven is
    // its method of this name, with the class's other methods in view (a
    // `this.other()` call runs the class's `other`). equivalentToSource is a
    // class too (its method of the same name), or a function.
    std::string method;
};

struct ProofCertificateReport {
    bool verified = false;
    bool hazardFree = false;
    bool deterministic = false;
    bool proofsValid = false;
    bool hasEquivalenceCheck = false;
    bool equivalent = true;
    bool hasRoundTripCheck = false;
    bool roundTripProven = true;
    bool smtProofCertified = false;
    std::string smtProofCertKind;
    // Why the equivalence / round-trip proof came out as it did (the
    // prover's own sentence), so an undecided proof says what stopped it.
    std::string equivalenceDetail;
    std::string roundTripDetail;
    // A counterexample was found (a function of no inputs has one with no args).
    bool hasCounterexample = false;
    std::vector<int64_t> counterexampleArgs;
    int64_t expectedOutput = 0;
    int64_t actualOutput = 0;
    // The counterexample's arguments and outputs are the bits of IEEE-754
    // doubles (the functions were compared over floats), not integers.
    bool counterexampleFloats = false;
    // The counterexample's aliasing (FunctionEquivResult::sameObjectAs): per
    // parameter, "this" or the other parameter it is, or "".
    std::vector<std::string> counterexampleSameObjectAs;
    // FunctionEquivResult::sameObjects: the counterexample's objects that are one.
    std::vector<std::vector<std::string>> counterexampleSameObjects;
    // What each counterexampleArgs value is: a parameter's name, or a field
    // path such as "this.n" or "v.x" (the equivalence's; empty for a round trip).
    std::vector<std::string> counterexampleParams;
    // FunctionEquivResult::argKinds: per argument, 2 undefined, 3 null (its
    // counterexampleArgs value unused); empty or 0 a number.
    std::vector<uint8_t> counterexampleArgKinds;
    // EquivReport::callsDiffer: the versions make different calls outside on
    // the counterexample's arguments (expectedOutput / actualOutput unused).
    std::string counterexampleCallsDiffer;
    std::vector<std::string> hazards;
    std::vector<std::string> lockstepHazards;
    std::vector<SynthesizedTestCase> synthesizedTests;
    std::string sha256;  // SHA-256 of the normalized source, hex
    std::string certificateJson;
    std::string error;
};

// Runs the unified Bronze formal verification & proof-certificate suite on an
// in-memory JS function:
//   1. Static symbolic hazard check (`checkModule`)
//   2. Replay audit: clock, unseeded random, iteration order, outer state
//      (`checkDeterministicLockstep`)
//   3. IL verification (`il::verify`), reported as `proofsValid`: the IL is
//      well formed. It does not prove that a guard stands before each
//      unchecked op (il_op.h).
//   4. Optional bit-exact equivalence proof (`proveSourceEquivalent`)
//   5. Optional codec round-trip proof (`proveRoundTripSource`)
//   6. Optional concolic path test synthesis (`synthesizeModuleTests`)
ProofCertificateReport proveJsFunction(std::string_view fnSource,
                                       const ProveOptions& opts = {});

}  // namespace bronze::check
