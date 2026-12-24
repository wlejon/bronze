#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <brass/interpreter/value.hpp>
#include <brass/gc/stack_map.hpp>

namespace brass {
class Module;
}
namespace brass::runtime {
class FunctionDispatchTable;
}

namespace bronze {

namespace il {
struct Module;
}
class DiagnosticSink;
class Heap;
class TieredProgramImage;

struct TieredEngineConfig {
    std::string entrySymbol = "main";
    std::vector<std::string> hostGlobals;
    bool emitDebugInfo = false;
    bool perThreadModuleData = true;
    // The program is kept for the life of the process (the evaluator retains
    // it: eval.cpp retainProgram), so its code never goes away under a
    // closure. Its functions then carry BRONZE_ABI_FN_FLAG_DIRECT_CALL and
    // compiled callers enter them without the runtime, as an image's do
    // (BrassBackend::setDirectJsCalls). A program the process may free gets
    // direct call sites only.
    bool livesForProcess = false;
    // The program is an app's first run, compiled to be harvested
    // (eval::EvalOptions::harvestOutPath; BrassBackend::setHarvestEvidence):
    // its MIR counts what an ahead-of-time module made to be harvested
    // counts, and its IC identity names it for the harvest.
    bool harvestEvidence = false;
    // Optional retained shared IL module for lazy AST body lowering and
    // live-feedback Tier-2 specialization without cloning the whole IL twice.
    std::shared_ptr<const il::Module> sharedIlModule;
    // Enable live in-memory IC + slow-counter Tier-2 specialization when true.
    bool enableLiveTier2Spec = false;
};

// Tells a program's builds to give up (stopBackgroundCompilation). `raised` is
// taken back when the stop is over, and `times` counts the stops, after `raised`
// is up: by the two a build that failed knows whether one ended it.
struct BuildCancel {
    std::atomic<bool> raised{false};
    std::atomic<uint64_t> times{0};
};

class BrassTieredProgram {
public:
    ~BrassTieredProgram();

    BrassTieredProgram(const BrassTieredProgram&) = delete;
    BrassTieredProgram& operator=(const BrassTieredProgram&) = delete;
    // Not movable: engines and brass handles hold pointers into this
    // program's data image and dispatch table.
    BrassTieredProgram(BrassTieredProgram&&) = delete;
    BrassTieredProgram& operator=(BrassTieredProgram&&) = delete;

    std::string_view entrySymbol() const noexcept { return entrySymbol_; }

    // A data symbol of the program (its import table, say), or a function's
    // pointer.
    void* symbolAddress(std::string_view name) const;

    // Runs the entry on the calling thread and returns its result bits. A
    // throw the program does not catch leaves as a C++
    // brass::runtime::BrassException (runtime/exception.h), whichever tier
    // was running the frame it came from.
    brass::RuntimeValue run();
    brass::RuntimeValue invoke(std::string_view fnName,
                               const std::vector<brass::RuntimeValue>& args = {});

    // This program's runtime state (function handles, tiering feedback,
    // MultiTierPipeline, background compiler). Owned per program so two
    // live programs never share handles or counters.
    brass::runtime::FunctionDispatchTable& dispatchTable() const noexcept { return *dispatchTable_; }
    brass::Module* mirModule() const noexcept { return mirModule_.get(); }
    const brass::ModuleStackMap* stackMaps() const noexcept;

    // Whether a run on another thread starts from fresh module data: true
    // when configured for multi-thread sharing; false for single-thread
    // dynamic evaluations.
    bool perThreadData() const noexcept { return perThreadData_; }
    // Whether the module defines any non-entry function or coroutine body
    // whose code/data could outlive the top-level run().
    bool hasEscapableCode() const noexcept { return hasEscapableCode_; }
    // Whether its functions carry BRONZE_ABI_FN_FLAG_DIRECT_CALL, which
    // holds only while no thread that has run it can still call it once it is
    // freed: whoever runs it must retain it, for the process or until the
    // thread's heap is gone (TieredEngineConfig::livesForProcess).
    bool entersDirectly() const noexcept { return entersDirectly_; }
    // Code pointers and dispatch-table tokens identifying this program's
    // functions and coroutine bodies on the GC heap.
    const std::vector<const void*>& codeTokens() const noexcept { return codeTokens_; }
    // The cell naming the module's per-thread data slot (bronze_abi.h,
    // `bronze_module_instance`); null when !perThreadData().
    const uint64_t* moduleSlotCell() const;
    // The program's IC identity record (bronze_abi_layout.h), what
    // embed::harvestInlineCaches takes.
    const void* icIdentity() const;

    // Drops the optimizations queued for this program and waits out the one
    // being compiled; later tier-ups queue again, and a loop whose code was
    // being built asks for it again. For a host about to exit, and for a
    // thread that ends while others run on.
    void stopBackgroundCompilation();
    // The calling thread is ending and `heap`, its heap, is about to go: what
    // the program keeps on it is dropped. Other threads may go on running it.
    void leaveHeap(Heap& heap);
    // Retains an opaque live Tier-2 specializer alive past dispatchTable_ teardown.
    void setTier2SpecializerOwner(std::shared_ptr<void> owner) { tier2SpecializerOwner_ = std::move(owner); }
    // Shared slot recording the thread that executes this non-shared program
    // (bound on first invoke so off-thread compileScript still recognizes the mutator).
    struct MutatorThreadSlot {
        std::once_flag once;
        std::atomic<bool> bound{false};
        std::thread::id id{};
    };
    std::shared_ptr<MutatorThreadSlot> mutatorThreadSlot() const noexcept { return mutatorThread_; }
    std::shared_ptr<BuildCancel> tier2Cancel() const noexcept { return tier2Cancel_; }
    // Total property IC slots allocated in `__bronze_ic_table` (base + live Tier-2 slack).
    uint32_t icSiteCapacity() const noexcept { return icSiteCapacity_; }
    // Words of the module's per-thread data for the cells of live Tier-2 code
    // (il2mir::kSpecCellsSymbol); 0 when !perThreadData().
    uint32_t specCellWords() const noexcept { return specCellWords_; }

private:
    friend class BrassTieredEngine;
    explicit BrassTieredProgram(std::string entrySymbol);
    void activateStackMaps() const;
    brass::RuntimeValue invokeUntranslated(std::string_view fnName,
                                           const std::vector<brass::RuntimeValue>& args);
    // Registers the calling thread's instance of the module's per-thread
    // data (bronze_module_instance), as the entry does on its way in.
    void enterThreadInstance() const;

    std::string entrySymbol_;
    bool perThreadData_ = false;
    bool hasEscapableCode_ = true;
    bool entersDirectly_ = false;
    uint32_t icSiteCapacity_ = 0;
    uint32_t specCellWords_ = 0;
    std::shared_ptr<MutatorThreadSlot> mutatorThread_;
    std::shared_ptr<BuildCancel> tier2Cancel_;
    std::mutex stopMutex_;
    std::vector<const void*> codeTokens_;

    // Destroyed in reverse: the dispatch table first
    // (which stops this program's background compiler, whose installs the
    // image observes), then the MIR module, then the image the code refers to.
    std::unique_ptr<TieredProgramImage> image_;
    std::unique_ptr<brass::Module> mirModule_;
    std::shared_ptr<void> tier2SpecializerOwner_;
    std::unique_ptr<brass::runtime::FunctionDispatchTable> dispatchTable_;
};

class BrassTieredEngine {
public:
    explicit BrassTieredEngine(const TieredEngineConfig& config = {});
    ~BrassTieredEngine();

    const TieredEngineConfig& config() const noexcept { return config_; }
    void setConfig(const TieredEngineConfig& config) { config_ = config; }

    std::unique_ptr<BrassTieredProgram> compile(const il::Module& module,
                                                DiagnosticSink& diags);

private:
    TieredEngineConfig config_;
};

}  // namespace bronze
