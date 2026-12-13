#pragma once

#include "codegen-brass/brass_tiered_engine.h"
#include "il/il.h"
#include "runtime/ic_harvest.h"

#include <brass/runtime/multi_tier_pipeline.hpp>

#include <any>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bronze::eval::detail {

struct LiveSnapshot {
    uint32_t rootIdx = 0;
    size_t rootInsts = 0;
    bool staticOnly = false;
    std::vector<uint32_t> selected;
    std::vector<uint32_t> extraDecls;
    runtime::LiveHarvestSnapshot live;
};

struct SpecializerState {
    std::shared_ptr<const il::Module> baseIl;
    std::vector<std::string> baseUniqueNames;
    std::unordered_map<std::string, uint32_t> nameToIdx;
    std::string entrySymbol;
    const uint64_t* icTable = nullptr;
    bool hasSlowCounts = false;
    uint64_t baseDigest = 0;
    std::vector<uint64_t> methodSites;
    std::vector<uint32_t> baseMethodIcSites;
    std::vector<uint32_t> baseGlobalReadKeys;
    std::vector<uint32_t> specialKeyIndices;
    mutable std::atomic<uint32_t> nextIcSite{0};
    uint32_t maxIcSites = 0;
    brass::runtime::FunctionDispatchTable* dispatchTable = nullptr;
    std::thread::id mutatorThreadId;
    std::shared_ptr<BrassTieredProgram::MutatorThreadSlot> mutatorThreadSlot;
    bool entersDirectly = false;

    std::any snapshotOnMutator(std::string_view fnName) const;
    brass::runtime::MultiTierPipeline::Tier2BuiltModule buildOnWorker(
        std::string_view fnName, std::any snapshotAny) const;
};

}  // namespace bronze::eval::detail
