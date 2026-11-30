#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bronze::check {

struct AotRoundtripOptions {
    int32_t domainMin = -10000;
    int32_t domainMax = 10000;
    bool enableAotIlPass = true;
    bool enableEGraph = true;
    bool enableCegis = true;
    bool enableGuardAbduction = true;
    bool requireFormalProof = true;
    uint32_t maxCegisCandidates = 1024;
};

struct AotRoundtripResult {
    bool verified = false;
    bool optimized = false;
    bool guarded = false;
    std::string functionName;
    std::vector<std::string> paramNames;
    std::string originalSource;
    std::string fastSource;
    std::string guardExpression;
    std::string guardedSource;
    std::string optimizedSource;
    std::string ruleName;
    std::string certificateHash;
    uint32_t opsBefore = 0;
    uint32_t opsAfter = 0;
    std::string summary;
    std::string error;
};

// Transforms JS through Bronze high-level AOT passes + Equality Saturation
// (E-Graph) + CEGIS + structured IL->JS reconstruction + Abductive Guard
// Synthesis, gating every emitted transform on `proveSourceEquivalent`.
AotRoundtripResult aotRoundtripOptimize(std::string_view fnSource,
                                        const AotRoundtripOptions& opts = {});

}  // namespace bronze::check
