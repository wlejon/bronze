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
    // For a program many threads run (BrassTieredProgram::perThreadData), null
    // otherwise: its slot cell, and the cells its specialized code takes, as
    // the image has them (each thread's are its delta away).
    const uint64_t* moduleSlotCell = nullptr;
    uint64_t* specCells = nullptr;
    uint32_t maxSpecCells = 0;
    mutable std::atomic<uint32_t> nextSpecCell{0};
    std::shared_ptr<BuildCancel> cancel;
    bool entersDirectly = false;

    void ensureInitialized() const;
    // `halfway`: for a frame of it in a loop, so a program's top level too,
    // and a function whose rest alone is what is built.
    std::any snapshotOnMutator(std::string_view fnName, bool halfway = false) const;
    // `entered`: the function to build in place of the snapshot's root, one
    // made to enter it at a loop (opt/core/osr_entry.h).
    brass::runtime::MultiTierPipeline::Tier2BuiltModule buildOnWorker(
        std::string_view fnName, std::any snapshotAny, const il::Function* entered = nullptr) const;
    // The build itself, which does not say why it made nothing.
    brass::runtime::MultiTierPipeline::Tier2BuiltModule build(
        std::string_view fnName, std::any snapshotAny, const il::Function* entered) const;
    // The loop of a frame and the rest of its function (jit_osr_entry.cpp).
    brass::runtime::MultiTierPipeline::OsrBuiltModule buildOsrOnWorker(
        const brass::runtime::MultiTierPipeline::OsrRequest& request, std::any snapshotAny) const;
    // Its unseen_after.
    bool unseenAfter(const brass::BasicBlock& header, const std::any& snapshotAny) const;
};

/// brass's Tier2ModuleProvider::osr_argument: the word that carries a value
/// held as an opt::OsrHeld, false for one it cannot.
bool osrArgument(uint8_t held, uint64_t bits, uint64_t& out);
/// Its osr_left: whether `result` is the record of one of opt::withCuts' exits.
bool osrLeft(uint64_t result, uint32_t& exit, const uint64_t*& values);

/// The most a tier-2 root may hold, for its IL and for what is left of one
/// entered halfway. One larger is optimized from its MIR alone, knowing nothing
/// of what it is given: every element read asks what it reads, some hundred
/// times slower, and takes as long to compile (a cloth's step, 1119
/// instructions of arithmetic over typed arrays: 0.9 s either way, then 2 ms a
/// call or 0.06). The build grows faster than the function: 2 s at 2200.
inline constexpr size_t kMaxRootBlocks = 560;
inline constexpr size_t kMaxRootInsts = 4000;

}  // namespace bronze::eval::detail
