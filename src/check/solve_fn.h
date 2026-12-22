#pragma once

#include <climits>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bronze::check {

class SymbolicHeapTable;

enum class SolveStatus : uint8_t {
    Sat,
    Unsat,
    Unknown,
    Error,
};

const char* solveStatusTag(SolveStatus status);

struct SoftConstraintSpec {
    std::string fnSource;
    uint64_t weight = 1;
    std::string label;
};

struct SolveOptions {
    int64_t targetReturn = 1;
    bool matchReturnValue = false;
    double targetFloat = 0.0;
    bool matchFloatReturn = false;

    int32_t domainMin = INT32_MIN;
    int32_t domainMax = INT32_MAX;
    std::unordered_map<std::string, std::pair<int32_t, int32_t>> varBounds;

    // Extended 1..64-bit integer options
    uint32_t bitWidth = 32;
    bool isUnsigned = false;
    bool hasDomainMin64 = false;
    int64_t domainMin64 = INT64_MIN;
    bool hasDomainMax64 = false;
    int64_t domainMax64 = INT64_MAX;
    std::unordered_map<std::string, std::pair<int64_t, int64_t>> varBounds64;

    // Continuous IEEE-754 float domain options (when floatParams == true)
    bool floatParams = false;
    double floatMin = -1e6;
    double floatMax = 1e6;
    std::unordered_map<std::string, std::pair<double, double>> floatVarBounds;

    // Fixed-length symbolic array parameters: paramName -> length
    std::unordered_map<std::string, uint32_t> arrayParamLengths;

    // Bounded symbolic string parameters: paramName -> maxLen (<= 8)
    std::unordered_map<std::string, uint32_t> stringParamLengths;

    // Symbolic object parameters: paramName -> field names
    std::unordered_map<std::string, std::vector<std::string>> objectParamFields;

    // Uninterpreted pure callback parameters: paramName set
    std::unordered_set<std::string> callbackParams;

    // Optional module preamble (constants, helpers, self-host intrinsic stubs)
    std::string preambleSource;

    bool minimizeResult = false;
    std::string minimizeExprSource;
    std::string maximizeExprSource;

    std::vector<SoftConstraintSpec> softConstraints;
    std::vector<std::pair<std::string, std::string>> namedConstraints; // (label, fnSource)

    std::string fnName;
    uint32_t maxConflicts = 10000;
    uint64_t timeoutMs = 0;
    bool requireCertifiedProof = false;
};

struct SolveResult {
    SolveStatus status = SolveStatus::Unknown;
    std::vector<int64_t> args;
    std::vector<double> floatArgs;
    bool hasFloatArgs = false;
    std::vector<std::string> paramNames;
    std::unordered_map<std::string, int64_t> modelMap;
    std::unordered_map<std::string, std::vector<int64_t>> arrayModels;
    std::unordered_map<std::string, std::string> stringModels;
    std::unordered_map<std::string, std::unordered_map<std::string, int64_t>> objectModels;
    int64_t returnValue = 0;
    double floatReturnValue = 0.0;
    bool hasObjectiveValue = false;
    int64_t objectiveValue = 0;
    uint64_t softCost = 0;
    bool optimal = true;
    std::vector<std::string> satisfiedSoft;
    std::vector<std::string> violatedSoft;
    std::vector<std::string> unsatCore;
    double solveTimeMs = 0.0;
    bool proofCertified = false;
    std::string proofCertKind;
    uint64_t proofStepsChecked = 0;
    std::string error;

    bool sat() const { return status == SolveStatus::Sat; }
    bool unsat() const { return status == SolveStatus::Unsat; }
};

std::string normalizeJsFunctionSource(std::string_view raw,
                                      std::string* outFnName = nullptr,
                                      std::string_view defaultName = "__solve_target");

SolveResult solveJsFunction(std::string_view fnSource,
                            const SolveOptions& opts = {});

struct SolveAllResult {
    std::vector<std::vector<int64_t>> solutions;
    std::vector<std::string> paramNames;
    SolveStatus stop = SolveStatus::Unknown;
    std::string error;
};

SolveAllResult solveAllJsFunction(std::string_view fnSource,
                                  size_t maxSolutions = 10,
                                  const SolveOptions& opts = {});

std::string exportJsFunctionSmt2(std::string_view fnSource,
                                 const SolveOptions& opts = {},
                                 std::string* errOut = nullptr);

std::string parameterHeapReadReason(const SymbolicHeapTable& heapTable,
                                    const std::vector<std::string>& paramNames);

enum class ConcreteResultKind : uint8_t { Number = 0, Boolean = 1, Nullish = 2 };

bool evalConcreteJsFunction(std::string_view fnSource,
                            const std::vector<int64_t>& args,
                            int64_t* outReturn,
                            std::string* errorOut = nullptr,
                            std::string_view fnFilter = "",
                            ConcreteResultKind* outKind = nullptr,
                            size_t* outParamCount = nullptr);

}  // namespace bronze::check
