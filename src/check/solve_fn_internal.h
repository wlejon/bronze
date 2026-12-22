#pragma once

#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/solve_fn.h"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <verify/bv_solver.hpp>

namespace bronze::check {

struct PreparedSolverContext {
    il::Module mod;
    const il::Function* fn = nullptr;
    uint32_t numParams = 0;
    std::vector<std::string> paramNames;
    brass::verify::BVContext ctx;
    std::vector<brass::verify::BVNodeId> argNodes;
    // Scalar var index in ctx.vars() per parameter (UINT32_MAX if array param)
    std::vector<uint32_t> scalarVarIdx;
    std::unordered_map<std::string, std::vector<uint32_t>> arrayVarIndices;
    struct StringVarIndices {
        uint32_t lenVarIdx = UINT32_MAX;
        std::vector<uint32_t> charVarIdx;
    };
    std::unordered_map<std::string, StringVarIndices> stringVarIndices;
    std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> objectVarIndices;
    std::unique_ptr<SymbolicHeapTable> heapTable;
    brass::verify::BVNodeId retNode = 0;
    brass::verify::BVNodeId retKind = 0;
    brass::verify::BVNodeId goalCond = 0;
    brass::verify::BVNodeId domainCond = 0;
    brass::verify::BVNodeId exceededBoundNode = 0;
    bool hitLoopUnrollBound = false;
    bool use64Bit = false;
};

bool prepareSolverContext(std::string_view fnSource,
                          const SolveOptions& opts,
                          PreparedSolverContext& prep,
                          std::string& errOut);

bool lowerExtraPredicate(PreparedSolverContext& prep,
                         std::string_view fnSource,
                         std::string_view virtualName,
                         brass::verify::BVNodeId& outRetNode,
                         std::string& errOut);

// Shared helpers defined in solve_fn.cpp and reused by solve_fn_ext.cpp
void populateSolverResultModels(const PreparedSolverContext& prep,
                                const std::vector<uint64_t>& model,
                                SolveResult& result);

brass::verify::BVNodeId effectiveGoalWithLoopGuard(PreparedSolverContext& prep,
                                                   brass::verify::BVNodeId rawGoal);

bool isLoopUnrollDomainExhausted(PreparedSolverContext& prep,
                                 const SolveOptions& opts,
                                 bool* outCertified = nullptr);

// Implemented in solve_fn_ext.cpp
SolveResult solveJsFunctionExtended(std::string_view fnSource, const SolveOptions& opts);

}  // namespace bronze::check
