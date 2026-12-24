#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <brass/codegen/jit_exec.hpp>
#include <brass/debug/source_loc.hpp>
#include <brass/mir/module.hpp>
#include <brass/object/object_writer.hpp>
#include <brass/runtime/multi_tier_pipeline.hpp>

#include "abi/bronze_abi.h"
#include "il/il.h"
#include "support/source.h"

namespace bronze {

class DiagnosticSink;

// What an object file gives a program beside its code, for a program the
// tiered pipeline runs from MIR: the bronze-owned tables and data cells
// (BrassBackend::buildDataImage), loaded into memory with their references
// to the program's functions bound to the pipeline's function pointers, and
// every symbol in it registered with the pipeline so each tier resolves the
// program's data where the image holds it.
//
// It is also how the runtime's stack walker sees the program: code the
// pipeline installs (Tier 1, Tier 2) is registered as code ranges as it is
// installed, with pc tables and inline-frame tables made from the compiler's
// line tables, and the frames the Tier-0 interpreter runs are reported
// through the process's interpreted-frame walker (runtime/interpreted_frames.h),
// both attributed to the function descriptors the image holds, a position
// inside a body compiled in place (lower/inline_guarded.h) to its callees'.
class TieredProgramImage {
public:
    // Loads `image` for `module` (the program's MIR, named after `il`),
    // whose entry is `entrySymbol`, into `pipeline`, and starts observing the
    // code it installs. Null (with a diagnostic) when the image does not load.
    static std::unique_ptr<TieredProgramImage> load(const brass::object::ObjectFile& image,
                                                    const brass::Module& module, const il::Module& il,
                                                    const std::string& entrySymbol,
                                                    brass::runtime::MultiTierPipeline& pipeline,
                                                    DiagnosticSink& diags);
    // A program whose tables are already in memory, `lookup` answering each
    // symbol's address (an AOT image's interpreted cold functions:
    // codegen-brass/cold_companion.h): observed and walked as load's are.
    static std::unique_ptr<TieredProgramImage> attach(std::function<void*(std::string_view)> lookup,
                                                      const brass::Module& module, const il::Module& il,
                                                      const std::string& entrySymbol,
                                                      brass::runtime::MultiTierPipeline& pipeline);
    ~TieredProgramImage();

    TieredProgramImage(const TieredProgramImage&) = delete;
    TieredProgramImage& operator=(const TieredProgramImage&) = delete;

    // A symbol the image defines, or null.
    void* symbolAddress(std::string_view name) const;

    // The descriptor of the program function MIR names `mirName`, or null
    // (a wrapper or a thunk, which is not a JS function of its own).
    const bronze_fn_desc* descriptorOf(std::string_view mirName) const;

    // A source position of the program's MIR as a pc-table entry would give
    // it (brass_backend_debug.cpp, translateDebugLocations): its file as an
    // index into the image's file table (BRONZE_PC_FILE_DESC for the
    // descriptor's own), and the descriptor's position where it has none.
    bronze_pc_entry translate(const brass::DebugLoc& loc, const bronze_fn_desc& desc) const;
    const char* fileName(uint32_t fileIndex) const;

    // The JS frames a position of `desc`'s code stands for, innermost first:
    // one per call compiled in place around it (`loc.inlined_at_id`, a scope
    // of `debug`) whose callee is a program function, each at its own
    // position, then `desc`'s own at the outermost call's. A scope whose
    // callee has no descriptor (a runtime function brass inlined) names no
    // frame: its positions are its call's, as the object writer's inline
    // frames report them (brass_backend_sections.cpp).
    struct JsFrame {
        const bronze_fn_desc* desc = nullptr;
        bronze_pc_entry pos{};
    };
    void expandInlined(const brass::DebugLoc& loc, const brass::DebugContext& debug, const bronze_fn_desc& desc,
                       std::vector<JsFrame>& out) const;

    // Resolves a function wrapper code pointer back to its source slice
    // lazily (20.2.3.5 Function.prototype.toString).
    // `outFile` is the whole file's text, the slice `outLength` bytes from `outBegin` in it.
    bool lookupFnSource(const void* code, std::string_view& outFile, uint32_t& outBegin, uint32_t& outLength) const;
    // The text of the file `file` points to the name of (fileName).
    bool lookupFileText(const char* file, std::string_view& outText) const;

    // Is found by no lookup from here on, and stops asking the pipeline it was
    // loaded into: the program is about to destroy both that and its module.
    void leaveRegistry();
    // That pipeline until then; read under the image registry's lock.
    brass::runtime::MultiTierPipeline* loadedPipeline() const { return pipeline_; }

private:
    TieredProgramImage() = default;
    // What load and attach share once the tables have addresses.
    void observe(const brass::Module& module, const il::Module& il, const std::string& entrySymbol,
                 brass::runtime::MultiTierPipeline& pipeline);
    void onCodeInstalled(const brass::runtime::InstalledCode& code);

    struct RangeRecord {
        bronze_code_range range{};
        std::vector<uint8_t> pcs;  // encoded (runtime/pc_table.h)
        std::vector<bronze_inline_frame> inlines;
    };

    struct FnMeta {
        std::string uniqueName;
        std::string displayName;
        uint32_t sourceFile = 0;
        uint32_t sourceBegin = 0;
        uint32_t sourceEnd = 0;
        uint32_t descFlags = 0;
        bool isCoroutineBody = false;
    };

    const brass::Module* module_ = nullptr;
    // Asked why tier 1 rejected a function (the profiler's rows); null once
    // detached. Under the image registry's lock.
    brass::runtime::MultiTierPipeline* pipeline_ = nullptr;
    std::unique_ptr<brass::codegen::JitExecutionEngine> data_;
    std::function<void*(std::string_view)> lookup_;
    std::string entrySymbol_;
    std::vector<std::string> sourceTexts_;
    std::vector<LineTable> lineTables_;
    std::vector<FnMeta> fnMeta_;
    std::unordered_map<std::string, uint32_t> metaByMirName_;
    // Resolved on first ask, misses included (descriptorOf).
    mutable std::mutex descsMutex_;
    mutable std::unordered_map<std::string, const bronze_fn_desc*> descs_;
    mutable std::deque<std::string> ownedNames_;
    mutable std::deque<bronze_fn_desc> ownedDescs_;
    std::unordered_map<uint32_t, uint32_t> fileIndexById_;
    uint32_t placeholderFileId_ = 0;
    const char* const* files_ = nullptr;
    uint32_t fileCount_ = 0;

    // Installs arrive on the mutator and on background compiler threads.
    std::mutex rangesMutex_;
    std::deque<RangeRecord> ranges_;
};

}  // namespace bronze
