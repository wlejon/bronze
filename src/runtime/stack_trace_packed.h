#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "abi/bronze_abi.h"

namespace bronze::runtime {

// Validates a BCR1 packed table header and inflates its bounds_blob (if compressed)
// into parallel arrays of size `raw->range_count`.
struct Bcr1Bounds {
    std::vector<const void*> codeAddr;
    std::vector<uint32_t> codeSize;
    std::vector<uint32_t> smChunkIdx;
    std::vector<uint32_t> smFnIdx;
};

bool isPackedCodeRangeCount(uint32_t count) noexcept;
const bronze_packed_code_table* asPackedCodeTable(const void* ranges, uint32_t count) noexcept;
bool readBcr1Bounds(const bronze_packed_code_table& raw, Bcr1Bounds& out);
bool readBcrDescCodes(const bronze_packed_code_table& raw, std::vector<const void*>& out);

struct MaterializedBcr1 {
    std::string namePool;
    std::vector<bronze_fn_desc> descs;
    std::vector<bronze_inline_frame> inlineFrames;
    std::vector<bronze_code_range> ranges;
};

struct PackedBcr1Table {
    const bronze_packed_code_table* raw = nullptr;
    std::once_flag once;
    std::unique_ptr<MaterializedBcr1> mat;

    const MaterializedBcr1* materialize();
    const bronze_code_range* rangeAt(uint32_t idx);
};

struct V2FnSlice {
    uint32_t count = 0;
    uint32_t entryStart = 0;
    uint32_t offDeltaPc = 0;
    uint32_t offDeltaLine = 0;
    uint32_t offCol = 0;
    uint32_t offFile = 0;
    uint32_t offFrame = 0;
};

struct InflatedPcChunk {
    uint32_t version = 1u;
    uint8_t pcShift = 0;
    uint32_t fnCount = 0;
    uint32_t totalEntries = 0;
    uint32_t offDeltaPc = 0;
    uint32_t offFlags = 0;
    uint32_t offDeltaLine = 0;
    uint32_t offCol = 0;
    uint32_t offFile = 0;
    uint32_t offFrame = 0;
    std::vector<uint8_t> data;
    std::vector<V2FnSlice> v2Slices;
};

struct PcChunkCache {
    static constexpr uint32_t kMagic = 0x5A544350u;  // "PCTZ"
    static constexpr uint32_t kVersion = 1u;
    static constexpr uint32_t kVersionV2 = 2u;
    static constexpr size_t kHeaderSize = 24u;
    std::mutex mu;
    std::unordered_map<const uint8_t*, std::shared_ptr<const InflatedPcChunk>> cache;

    static uint32_t readU32Le(const uint8_t* p) noexcept;
    std::shared_ptr<const InflatedPcChunk> get(const uint8_t* chunk);
    void evict(const std::vector<const uint8_t*>& ptrs);
};

bool lookupPcChunkV2(const InflatedPcChunk& chunk, uint32_t fnIdx,
                     uint32_t pcOffset, bronze_pc_entry& out) noexcept;

PcChunkCache& pcChunks();

}  // namespace bronze::runtime
