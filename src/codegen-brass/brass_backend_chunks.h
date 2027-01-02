#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <brass/object/object_writer.hpp>

namespace bronze::codegen {

struct ChunkRef {
    std::string sym;
    uint32_t fnIndex = 0;
};

struct PcTableChunkInput {
    std::string fnName;
    std::vector<uint8_t> encoded;
    uint32_t entryCount = 0;
};

std::unordered_map<std::string, ChunkRef> emitChunkedPcTables(
    brass::object::ObjectFile& obj, brass::object::Section& roSec, int32_t roIdx,
    const std::string& entrySymbol, const std::vector<PcTableChunkInput>& items);

std::unordered_map<std::string, ChunkRef> emitChunkedStackMaps(
    brass::object::ObjectFile& obj, brass::object::Section& roSec, int32_t roIdx,
    const std::string& entrySymbol);

}  // namespace bronze::codegen
