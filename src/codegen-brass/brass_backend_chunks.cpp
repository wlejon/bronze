#include "codegen-brass/brass_backend_chunks.h"

#include "codegen-brass/brass_backend_sections.h"
#include "support/deflate.h"
#include "support/parallel.h"

#include <brass/gc/code_stack_maps.hpp>
#include <brass/gc/stack_map.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace bronze::codegen {

namespace {

using brass::object::ObjectFile;
using brass::object::Section;
using brass::object::SymbolBinding;
using brass::object::SymbolType;

constexpr uint32_t kPcTableChunkMagic = 0x5A544350u;  // "PCTZ"
constexpr uint32_t kPcTableChunkVersion = 1u;
constexpr size_t kChunkTargetBytes = 256u * 1024u;

void emitU32Le(Section& sec, uint32_t v) { sec.emit32(v); }

void writeU32Le(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

struct CompressedChunk {
    uint8_t codec = 0;
    uint32_t fnCount = 0;
    uint32_t rawSize = 0;
    uint32_t compSize = 0;
    std::vector<uint8_t> payload;
};

bool finishChunk(std::vector<uint8_t> raw, uint32_t fnCount, CompressedChunk& out) {
    if (raw.empty() || raw.size() > std::numeric_limits<uint32_t>::max()) return false;
    out.fnCount = fnCount;
    out.rawSize = static_cast<uint32_t>(raw.size());
    std::vector<uint8_t> comp = support::deflate::deflateRaw(raw.data(), raw.size());
    if (!comp.empty() && comp.size() < raw.size() && comp.size() <= std::numeric_limits<uint32_t>::max()) {
        out.codec = 1;
        out.compSize = static_cast<uint32_t>(comp.size());
        out.payload = std::move(comp);
    } else {
        out.codec = 0;
        out.compSize = out.rawSize;
        out.payload = std::move(raw);
    }
    return true;
}

// A stack map matters to the collector only if it has a non-empty slot area
// or at least one safepoint record with a live root. Wrappers and leaf thunks
// routinely record call safepoints with zero roots; skipping them avoids
// emitting useless stack maps and code-range entries.
bool hasLiveStackMap(const brass::FunctionStackMap& fnMap) {
    if (fnMap.records.empty()) return false;
    if (fnMap.slot_area_hi > fnMap.slot_area_lo) return true;
    for (const auto& rec : fnMap.records) {
        if (!rec.roots.empty()) return true;
    }
    return false;
}

// Canonicalize root order per record so identical live sets dedup and delta-
// encode cleanly regardless of emitter insertion order.
void canonicalizeStackMapRoots(brass::FunctionStackMap& fnMap) {
    for (auto& rec : fnMap.records) {
        if (rec.roots.size() < 2) continue;
        std::sort(rec.roots.begin(), rec.roots.end(),
                  [](const brass::StackMapRootLocation& a, const brass::StackMapRootLocation& b) {
                      return std::make_tuple(static_cast<uint8_t>(a.kind),
                                             static_cast<uint8_t>(a.value),
                                             static_cast<uint8_t>(a.reg.reg_class),
                                             a.reg.code,
                                             a.offset_from_rbp) <
                             std::make_tuple(static_cast<uint8_t>(b.kind),
                                             static_cast<uint8_t>(b.value),
                                             static_cast<uint8_t>(b.reg.reg_class),
                                             b.reg.code,
                                             b.offset_from_rbp);
                  });
    }
}

}  // namespace

ChunkTable emitChunkedPcTables(
    ObjectFile& obj, Section& roSec, int32_t roIdx,
    const std::string& entrySymbol, const std::vector<PcTableChunkInput>& items) {
    ChunkTable out;
    if (items.empty()) return out;

    // Global dedup in deterministic input order.
    std::unordered_map<std::string, size_t> dedup;
    std::vector<size_t> uniqueItems;
    std::vector<size_t> itemToUnique(items.size(), static_cast<size_t>(-1));
    uniqueItems.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].entryCount == 0 || items[i].encoded.empty()) continue;
        std::string key;
        key.reserve(4 + items[i].encoded.size());
        const uint32_t cnt = items[i].entryCount;
        key.push_back(static_cast<char>(cnt & 0xFFu));
        key.push_back(static_cast<char>((cnt >> 8) & 0xFFu));
        key.push_back(static_cast<char>((cnt >> 16) & 0xFFu));
        key.push_back(static_cast<char>((cnt >> 24) & 0xFFu));
        key.append(reinterpret_cast<const char*>(items[i].encoded.data()), items[i].encoded.size());
        auto [it, inserted] = dedup.emplace(std::move(key), uniqueItems.size());
        if (inserted) uniqueItems.push_back(i);
        itemToUnique[i] = it->second;
    }
    if (uniqueItems.empty()) return out;

    // Pack unique entries into ~256 KB uncompressed chunks.
    std::vector<std::vector<size_t>> chunks;
    std::vector<std::pair<uint32_t, uint32_t>> uniqueLoc(uniqueItems.size());
    size_t curBytes = 0;
    for (size_t u = 0; u < uniqueItems.size(); ++u) {
        const auto& item = items[uniqueItems[u]];
        const size_t addBytes = 8 + item.encoded.size();
        if (chunks.empty() ||
            (!chunks.back().empty() &&
             (curBytes + addBytes > kChunkTargetBytes ||
              curBytes + addBytes > std::numeric_limits<uint32_t>::max()))) {
            chunks.emplace_back();
            curBytes = 0;
        }
        uniqueLoc[u] = {static_cast<uint32_t>(chunks.size() - 1),
                        static_cast<uint32_t>(chunks.back().size())};
        chunks.back().push_back(uniqueItems[u]);
        curBytes += addBytes;
    }

    std::vector<CompressedChunk> built(chunks.size());
    std::vector<uint8_t> ok(chunks.size(), 0);
    auto buildChunk = [&](size_t ci) {
        const auto& members = chunks[ci];
        const size_t dirBytes = members.size() * 8;
        size_t total = dirBytes;
        for (size_t idx : members) total += items[idx].encoded.size();
        if (total > std::numeric_limits<uint32_t>::max()) return;
        std::vector<uint8_t> raw(total);
        size_t dataOff = dirBytes;
        for (size_t m = 0; m < members.size(); ++m) {
            const auto& item = items[members[m]];
            writeU32Le(raw.data() + m * 8, static_cast<uint32_t>(dataOff));
            writeU32Le(raw.data() + m * 8 + 4, item.entryCount);
            if (!item.encoded.empty()) {
                std::copy(item.encoded.begin(), item.encoded.end(), raw.begin() + static_cast<std::ptrdiff_t>(dataOff));
                dataOff += item.encoded.size();
            }
        }
        ok[ci] = finishChunk(std::move(raw), static_cast<uint32_t>(members.size()), built[ci]) ? 1 : 0;
    };
    if (chunks.size() >= 4) {
        std::vector<size_t> order(chunks.size());
        for (size_t i = 0; i < chunks.size(); ++i) order[i] = i;
        parallelForEach(order, threadsForWork(0, chunks.size(), chunks.size(), 4), buildChunk);
    } else {
        for (size_t i = 0; i < chunks.size(); ++i) buildChunk(i);
    }

    std::vector<uint32_t> denseChunkIdx(chunks.size(), UINT32_MAX);
    for (size_t ci = 0; ci < chunks.size(); ++ci) {
        if (!ok[ci]) continue;
        roSec.align_to(4);
        const size_t off = roSec.data.size();
        emitU32Le(roSec, kPcTableChunkMagic);
        emitU32Le(roSec, kPcTableChunkVersion);
        roSec.emit8(built[ci].codec);
        roSec.emit8(0);
        roSec.emit8(0);
        roSec.emit8(0);
        emitU32Le(roSec, built[ci].fnCount);
        emitU32Le(roSec, built[ci].rawSize);
        emitU32Le(roSec, built[ci].compSize);
        roSec.emit_bytes(built[ci].payload);
        std::string sym = moduleSymbolName(entrySymbol, "__bronze_pc_table_chunk_" + std::to_string(ci));
        obj.add_symbol({sym, roIdx, off, roSec.data.size() - off,
                        SymbolBinding::Local, SymbolType::Object});
        denseChunkIdx[ci] = static_cast<uint32_t>(out.chunkSyms.size());
        out.chunkSyms.push_back(std::move(sym));
    }

    out.refs.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const size_t u = itemToUnique[i];
        if (u == static_cast<size_t>(-1)) continue;
        const auto [ci, fi] = uniqueLoc[u];
        const uint32_t dci = denseChunkIdx[ci];
        if (dci != UINT32_MAX) {
            out.refs.emplace(items[i].fnName, ChunkRef{out.chunkSyms[dci], dci, fi});
        }
    }
    return out;
}

ChunkTable emitChunkedStackMaps(
    ObjectFile& obj, Section& roSec, int32_t roIdx, const std::string& entrySymbol) {
    ChunkTable out;
    const auto& stackMapFns = obj.stack_maps.functions();
    const size_t smCount = stackMapFns.size();
    if (smCount == 0) return out;

    // Encode stripped single-function maps in parallel for exact dedup keys.
    std::vector<std::vector<uint8_t>> encodedSingle(smCount);
    auto encodeSingle = [&](size_t idx) {
        const auto& fnMap = stackMapFns[idx];
        if (!hasLiveStackMap(fnMap)) return;
        brass::FunctionStackMap stripped = fnMap;
        stripped.function_name.clear();
        stripped.code_offset = 0;
        stripped.code_size = 0;
        canonicalizeStackMapRoots(stripped);
        brass::ModuleStackMap one;
        one.functions().push_back(std::move(stripped));
        encodedSingle[idx] = brass::encode_stack_maps(one);
    };
    if (smCount >= 64) {
        std::vector<size_t> order(smCount);
        for (size_t i = 0; i < smCount; ++i) order[i] = i;
        parallelForEach(order, threadsForWork(0, smCount, smCount, 64), encodeSingle);
    } else {
        for (size_t i = 0; i < smCount; ++i) encodeSingle(i);
    }

    // Global dedup in deterministic index order.
    std::unordered_map<std::string, size_t> dedup;
    std::vector<size_t> uniqueIdx;
    std::vector<size_t> estSizes;
    std::vector<size_t> fnToUnique(smCount, static_cast<size_t>(-1));
    for (size_t i = 0; i < smCount; ++i) {
        if (encodedSingle[i].empty() || stackMapFns[i].function_name.empty()) continue;
        std::string key(reinterpret_cast<const char*>(encodedSingle[i].data()), encodedSingle[i].size());
        auto [it, inserted] = dedup.emplace(std::move(key), uniqueIdx.size());
        if (inserted) {
            uniqueIdx.push_back(i);
            estSizes.push_back(encodedSingle[i].size());
        }
        fnToUnique[i] = it->second;
    }
    encodedSingle.clear();
    encodedSingle.shrink_to_fit();
    dedup.clear();
    if (uniqueIdx.empty()) return out;

    // Pack unique stripped maps into ~256 KB chunks.
    std::vector<std::vector<size_t>> chunks;
    std::vector<std::pair<uint32_t, uint32_t>> uniqueLoc(uniqueIdx.size());
    size_t curEst = 0;
    for (size_t u = 0; u < uniqueIdx.size(); ++u) {
        const size_t est = estSizes[u];
        if (chunks.empty() || (!chunks.back().empty() && curEst + est > kChunkTargetBytes)) {
            chunks.emplace_back();
            curEst = 0;
        }
        uniqueLoc[u] = {static_cast<uint32_t>(chunks.size() - 1),
                        static_cast<uint32_t>(chunks.back().size())};
        chunks.back().push_back(uniqueIdx[u]);
        curEst += est;
    }

    std::vector<CompressedChunk> built(chunks.size());
    std::vector<uint8_t> ok(chunks.size(), 0);
    auto buildChunk = [&](size_t ci) {
        const auto& members = chunks[ci];
        brass::ModuleStackMap chunkMod;
        chunkMod.functions().reserve(members.size());
        for (size_t idx : members) {
            brass::FunctionStackMap stripped = stackMapFns[idx];
            stripped.function_name.clear();
            stripped.code_offset = 0;
            stripped.code_size = 0;
            canonicalizeStackMapRoots(stripped);
            chunkMod.functions().push_back(std::move(stripped));
        }
        std::vector<uint8_t> raw = brass::encode_stack_maps(chunkMod);
        ok[ci] = finishChunk(std::move(raw), static_cast<uint32_t>(members.size()), built[ci]) ? 1 : 0;
    };
    if (chunks.size() >= 4) {
        std::vector<size_t> order(chunks.size());
        for (size_t i = 0; i < chunks.size(); ++i) order[i] = i;
        parallelForEach(order, threadsForWork(0, chunks.size(), chunks.size(), 4), buildChunk);
    } else {
        for (size_t i = 0; i < chunks.size(); ++i) buildChunk(i);
    }

    std::vector<uint32_t> denseChunkIdx(chunks.size(), UINT32_MAX);
    for (size_t ci = 0; ci < chunks.size(); ++ci) {
        if (!ok[ci]) continue;
        roSec.align_to(4);
        const size_t off = roSec.data.size();
        emitU32Le(roSec, brass::kStackMapChunkMagic);
        emitU32Le(roSec, brass::kStackMapChunkVersion);
        roSec.emit8(built[ci].codec);
        roSec.emit8(0);
        roSec.emit8(0);
        roSec.emit8(0);
        emitU32Le(roSec, built[ci].rawSize);
        emitU32Le(roSec, built[ci].compSize);
        roSec.emit_bytes(built[ci].payload);
        std::string sym = moduleSymbolName(entrySymbol, "__bronze_stack_map_chunk_" + std::to_string(ci));
        obj.add_symbol({sym, roIdx, off, roSec.data.size() - off,
                        SymbolBinding::Local, SymbolType::Object});
        denseChunkIdx[ci] = static_cast<uint32_t>(out.chunkSyms.size());
        out.chunkSyms.push_back(std::move(sym));
    }

    out.refs.reserve(smCount);
    for (size_t i = 0; i < smCount; ++i) {
        const size_t u = fnToUnique[i];
        if (u == static_cast<size_t>(-1)) continue;
        const auto [ci, fi] = uniqueLoc[u];
        const uint32_t dci = denseChunkIdx[ci];
        if (dci != UINT32_MAX) {
            out.refs.emplace(stackMapFns[i].function_name, ChunkRef{out.chunkSyms[dci], dci, fi});
        }
    }
    return out;
}

}  // namespace bronze::codegen
