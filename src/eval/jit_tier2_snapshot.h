#pragma once

#include "codegen-brass/brass_tiered_engine.h"
#include "il/il.h"
#include "runtime/ic_harvest.h"

#include <brass/runtime/multi_tier_pipeline.hpp>

#include <any>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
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
    mutable std::once_flag initOnce;
    mutable std::vector<std::string> baseUniqueNames;
    mutable std::unordered_map<std::string, uint32_t> nameToIdx;
    std::string entrySymbol;
    const uint64_t* icTable = nullptr;
    bool hasSlowCounts = false;
    mutable uint64_t baseDigest = 0;
    mutable std::vector<uint64_t> methodSites;
    mutable std::vector<uint32_t> baseMethodIcSites;
    mutable std::vector<uint32_t> baseGlobalReadKeys;
    mutable std::vector<uint32_t> specialKeyIndices;
    mutable std::atomic<uint32_t> nextIcSite{0};
    uint32_t maxIcSites = 0;
    brass::runtime::FunctionDispatchTable* dispatchTable = nullptr;
    std::thread::id mutatorThreadId;
    std::shared_ptr<BrassTieredProgram::MutatorThreadSlot> mutatorThreadSlot;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
    bool entersDirectly = false;

    void ensureInitialized() const;
    std::any snapshotOnMutator(std::string_view fnName) const;
    brass::runtime::MultiTierPipeline::Tier2BuiltModule buildOnWorker(
        std::string_view fnName, std::any snapshotAny) const;
};

}  // namespace bronze::eval::detail
