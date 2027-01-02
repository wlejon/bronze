#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <brass/object/object_writer.hpp>

#include "codegen-brass/brass_backend_chunks.h"
#include "il/il.h"

namespace bronze::codegen {

struct PackedDescTable {
    std::string namePool;  // NUL-terminated deduped strings; offset 0 is ""
    std::unordered_map<std::string, uint32_t> nameOffsets;
    std::vector<uint32_t> nameOff;
    std::vector<uint32_t> fileIdx;  // UINT32_MAX = ""
    std::vector<uint32_t> defLine;
    std::vector<uint32_t> defCol;
    std::vector<uint32_t> flags;
    std::vector<std::string> codeSyms;
    std::unordered_map<std::string, uint32_t> fnToDescIdx;
    // Maps uniqueNames[i] -> desc index for every compiled function with a desc.
    std::unordered_map<std::string, uint32_t> uniqueNameToDescIdx;
};

PackedDescTable collectFunctionDescriptors(const std::string& entrySymbol,
                                           const il::Module& module,
                                           const std::vector<std::string>& uniqueNames);

struct PackedInlineFrame {
    uint32_t descIdx = 0;
    uint32_t line = 0;
    uint32_t col = 0;
    uint32_t fileIdx = 0;
    uint32_t parent = 0;
};

struct PackedRangeInput {
    std::string codeSym;
    uint32_t codeSize = 0;
    uint32_t descIdx = UINT32_MAX;
    uint32_t pcChunkIdx = UINT32_MAX;
    uint32_t pcFnIdx = 0;
    uint32_t smChunkIdx = UINT32_MAX;
    uint32_t smFnIdx = 0;
    uint32_t inlOff = 0;
    uint32_t inlCnt = 0;
    uint32_t flags = 0;
};

// Emits BCR1 packed code table at `<entry>_code_ranges` / `bronze_object_code_ranges`
// and count (with BRONZE_CODE_RANGE_COUNT_PACKED) at `<entry>_code_range_count` /
// `bronze_object_code_range_count`. When `ranges` is empty, emits count = 0 (unpacked).
void emitPackedCodeTable(brass::object::ObjectFile& obj,
                         brass::object::Section& roSec,
                         int32_t roIdx,
                         const std::string& entrySymbol,
                         const std::string& filesSym,
                         uint32_t fileCount,
                         const PackedDescTable& descs,
                         const ChunkTable& pcChunks,
                         const ChunkTable& smChunks,
                         const std::vector<PackedInlineFrame>& inlineFrames,
                         const std::vector<PackedRangeInput>& ranges);

// Emits deflated `__bronze_deopt_sites` blob (12-byte "\x01DSZ" + u32 rawLen + u32 compLen
// header when smaller than raw, otherwise raw NUL-terminated string).
void emitDeflatedDeoptSites(brass::object::ObjectFile& obj,
                            brass::object::Section& roSec,
                            int32_t roIdx,
                            const std::string& entrySymbol,
                            const std::string& text);

// Emits `__bronze_source_texts` and deflated `__bronze_source_map` (referencing
// desc indices in `descs`). Returns true if any source entries were emitted.
bool emitPackedSourceMap(brass::object::ObjectFile& obj,
                         brass::object::Section& roSec,
                         int32_t roIdx,
                         const std::string& entrySymbol,
                         const il::Module& module,
                         const std::vector<std::string>& uniqueNames,
                         const std::vector<std::vector<uint8_t>>* compressedSources,
                         const PackedDescTable& descs);

}  // namespace bronze::codegen
