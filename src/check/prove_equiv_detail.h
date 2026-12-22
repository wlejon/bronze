#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <verify/bv_solver.hpp>

#include "check/certified_solve_helper.h"
#include "check/prove_equiv.h"
#include "check/prove_equiv_heap.h"
#include "check/prove_equiv_sym.h"
#include "modules/modules.h"

namespace bronze::check::equiv_detail {

constexpr size_t kMaxSolveCone = 500000;

struct Aliasing {
    std::vector<std::string> argRoot;
    std::vector<std::string> argToken;
    std::map<std::string, std::string> seeds;
    bool grouped = false;
};

struct RunObjects {
    std::set<std::string> receivers;
    std::set<std::string> written;
    std::set<std::string> strings;
    std::set<std::pair<std::string, std::string>> compared;
};

extern thread_local std::set<uint32_t>* t_functionValues;

const std::string& effectiveFnName(const il::Function& fn);
bool functionMatchesName(const il::Function& fn, std::string_view query);
bool ilFunctionsIdentical(const il::Module& modA, const il::Function& a,
                          const il::Module& modB, const il::Function& b);
bool lowerFileToModule(const std::string& path,
                       const std::vector<modules::ModuleRoot>& moduleRoots,
                       const std::string& importMapPath,
                       il::Module& outMod,
                       std::string& errorMsg);

std::vector<uint32_t> methodsNamed(const il::Module& mod, const std::string& key);
bool sameFunctionDeep(const il::Module& modA, uint32_t ai, const il::Module& modB, uint32_t bi,
                      std::set<std::pair<uint32_t, uint32_t>>& assumed);
bool sameModuleInit(const il::Module& a, const il::Module& b);

bool stringsMayMeetPlus(const il::Module& mod, const il::Function& fn);
void nullTestedFieldKeys(const il::Module& mod, std::set<std::string>& out);
brass::verify::SolveOutcome solveDeep(const brass::verify::BVContext& ctx, brass::verify::BVNodeId cond);
CertifiedSolveSummary solveDeepCertified(const brass::verify::BVContext& ctx, brass::verify::BVNodeId cond);
bool callsDivergeUnder(const brass::verify::BVContext& ctx, brass::verify::BVNodeId oldW,
                       brass::verify::BVNodeId newW, brass::verify::BVNodeId start,
                       brass::verify::BVNodeId oldStart, brass::verify::BVNodeId newStart,
                       const std::vector<brass::verify::BVNodeId>& notExceeded,
                       const std::vector<brass::verify::BVNodeId>& decided,
                       const std::vector<brass::verify::BVNodeId>& oldOut,
                       const std::vector<brass::verify::BVNodeId>& newOut,
                       const std::vector<uint64_t>& model, std::string& out);
void collectFunctionValues(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root,
                           std::set<uint32_t>& out);

bool coneHasUf(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root, std::string_view name);
bool coneUnknownsAreTypeofTests(const brass::verify::BVContext& ctx, brass::verify::BVNodeId root);

FunctionEquivResult compareIlFunctionPairRoots(const il::Module& oldMod,
                                               const il::Function& oldFn,
                                               const il::Module& newMod,
                                               const il::Function& newFn,
                                               bool strictJs32Bitwise,
                                               int32_t domainMin,
                                               int32_t domainMax,
                                               const Aliasing* al,
                                               RunObjects* objs,
                                               bool intArgsOverDoubles = false,
                                               const std::vector<bool>* kindedParams = nullptr);

}  // namespace bronze::check::equiv_detail
