#pragma once

#include "check/prove_il_mir_rich.h"
#include "check/prove_equiv_sym.h"

#include <verify/bv_solver.hpp>
#include <verify/mir_sym_exec.hpp>

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace bronze::check::rich_detail {

using SlotKey = std::pair<uint32_t, uint32_t>;

struct RichVal {
    brass::verify::BVNodeId val = 0;
    brass::verify::BVNodeId kind = 0;
    brass::verify::BVNodeId isTdzErr = 0;
    brass::verify::BVNodeId i32Val = 0;
    bool isI32 = false;
};

struct RichSlotState {
    brass::verify::BVNodeId val = 0;
    brass::verify::BVNodeId kind = 0;
    brass::verify::BVNodeId isTdz = 0;
};

struct RichEnvState {
    std::vector<CertifiedEnvSlot> specs;
    std::map<SlotKey, size_t> slotIndex;
    std::vector<RichSlotState> slots;

    void initFromSpecs(brass::verify::BVContext& ctx, const std::vector<CertifiedEnvSlot>& envSpecs,
                       int32_t domainMin, int32_t domainMax, brass::verify::BVNodeId& inoutGuard);
    brass::verify::BVNodeId mirWordOf(brass::verify::BVContext& ctx, size_t i) const;
};

struct RichIlOutcome {
    RichVal ret;
    brass::verify::BVNodeId threw = 0;
    RichVal thrown;
    brass::verify::BVNodeId exceed = 0;
    std::vector<RichSlotState> normalEnv;
    std::vector<RichSlotState> throwEnv;
};

brass::verify::BVNodeId bAnd(brass::verify::BVContext& ctx, brass::verify::BVNodeId a, brass::verify::BVNodeId b);
brass::verify::BVNodeId bOr(brass::verify::BVContext& ctx, brass::verify::BVNodeId a, brass::verify::BVNodeId b);
brass::verify::BVNodeId bNot(brass::verify::BVContext& ctx, brass::verify::BVNodeId a);
brass::verify::BVNodeId floatSameValueDiff(brass::verify::BVContext& ctx, brass::verify::BVNodeId a, brass::verify::BVNodeId b);
brass::verify::BVNodeId jsBoolTruth(brass::verify::BVContext& ctx, brass::verify::BVNodeId v);
brass::verify::BVNodeId encodeValAsBronzeAbi64(brass::verify::BVContext& ctx, brass::verify::BVNodeId val64, brass::verify::BVNodeId kind);

bool validateRichOptions(const CertifiedIlTvOptions& opts, size_t nSrcParams, std::string& errOut);
bool checkRichIlFunction(const il::Module& mod, const il::Function& fn,
                         const CertifiedIlTvOptions& opts, std::string& reasonOut);
bool runRichIlSymbolic(brass::verify::BVContext& ctx, const il::Module& mod, const il::Function& fn,
                       const std::vector<RichVal>& callerArgs, const RichEnvState& envLayout,
                       const CertifiedIlTvOptions& opts, RichIlOutcome& out, std::string& reasonOut);

}  // namespace bronze::check::rich_detail
