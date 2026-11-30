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
    std::unique_ptr<SymbolicHeapTable> heapTable;
    brass::verify::BVNodeId retNode = 0;
    brass::verify::BVNodeId retKind = 0;
    brass::verify::BVNodeId goalCond = 0;
    brass::verify::BVNodeId domainCond = 0;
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

// Implemented in solve_fn_ext.cpp
SolveResult solveJsFunctionExtended(std::string_view fnSource, const SolveOptions& opts);

}  // namespace bronze::check
