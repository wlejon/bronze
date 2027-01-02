#include "runtime/stack_trace_packed.h"

#include "support/deflate.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace bronze::runtime {

namespace {

uint32_t readU32Le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool isBcr2(const bronze_packed_code_table& raw) noexcept {
    return raw.magic == BRONZE_PACKED_CODE_TABLE_MAGIC_V2 &&
           raw.version == BRONZE_PACKED_CODE_TABLE_VER_V2;
}

bool validBcr1Header(const bronze_packed_code_table& raw) noexcept {
    const bool v1 = raw.magic == BRONZE_PACKED_CODE_TABLE_MAGIC &&
                    raw.version == BRONZE_PACKED_CODE_TABLE_VER;
    const bool v2 = isBcr2(raw) && raw.desc_codes == nullptr;
    return (v1 || v2) &&
           raw.range_count > 0 && raw.range_count < BRONZE_CODE_RANGE_COUNT_PACKED &&
           raw.code_addrs != nullptr && raw.bounds_blob != nullptr;
}

bool loadBlob(const uint8_t* src, uint32_t rawSize, uint32_t compSize, std::vector<uint8_t>& out) {
    if (!src || rawSize == 0 || rawSize > support::deflate::kMaxInflateSourceBytes) return false;
    if (compSize == 0) {
        out.assign(src, src + rawSize);
        return true;
    }
    std::string tmp;
    if (!support::deflate::inflateRawExact(src, compSize, rawSize, tmp)) return false;
    out.assign(tmp.begin(), tmp.end());
    return true;
}

}  // namespace

bool isPackedCodeRangeCount(uint32_t count) noexcept {
    return (count & BRONZE_CODE_RANGE_COUNT_PACKED) != 0;
}

const bronze_packed_code_table* asPackedCodeTable(const void* ranges, uint32_t count) noexcept {
    if (!ranges || !isPackedCodeRangeCount(count)) return nullptr;
    const auto* tbl = static_cast<const bronze_packed_code_table*>(ranges);
    if (!validBcr1Header(*tbl)) return nullptr;
    if ((count & ~BRONZE_CODE_RANGE_COUNT_PACKED) != tbl->range_count) return nullptr;
    return tbl;
}

bool readBcr1Bounds(const bronze_packed_code_table& raw, Bcr1Bounds& out) {
    if (!validBcr1Header(raw)) return false;
    const bool v2 = isBcr2(raw);
    const uint64_t expected = static_cast<uint64_t>(raw.range_count) * (v2 ? 16u : 12u);
    if (raw.bounds_raw_size != expected) return false;
    std::vector<uint8_t> buf;
    if (!loadBlob(raw.bounds_blob, raw.bounds_raw_size, raw.bounds_comp_size, buf)) return false;
    const uint32_t n = raw.range_count;
    out.codeAddr.resize(n);
    out.codeSize.resize(n);
    out.smChunkIdx.resize(n);
    out.smFnIdx.resize(n);
    const uint8_t* pOff = v2 ? buf.data() : nullptr;
    const uint8_t* p0 = v2 ? (buf.data() + static_cast<size_t>(n) * 4u) : buf.data();
    const uint8_t* p1 = p0 + static_cast<size_t>(n) * 4u;
    const uint8_t* p2 = p1 + static_cast<size_t>(n) * 4u;
    const auto baseAddr = reinterpret_cast<uintptr_t>(raw.code_addrs);
    uint32_t prevOff = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (v2) {
            prevOff = static_cast<uint32_t>(prevOff + readU32Le(pOff + static_cast<size_t>(i) * 4u));
            if (prevOff == UINT32_MAX) {
                out.codeAddr[i] = nullptr;
            } else {
                if (prevOff > std::numeric_limits<uintptr_t>::max() - baseAddr) return false;
                out.codeAddr[i] = reinterpret_cast<const void*>(baseAddr + prevOff);
            }
        } else {
            out.codeAddr[i] = raw.code_addrs[i];
        }
        out.codeSize[i] = readU32Le(p0 + static_cast<size_t>(i) * 4u);
        out.smChunkIdx[i] = readU32Le(p1 + static_cast<size_t>(i) * 4u);
        out.smFnIdx[i] = readU32Le(p2 + static_cast<size_t>(i) * 4u);
    }
    return true;
}

bool readBcrDescCodes(const bronze_packed_code_table& raw, std::vector<const void*>& out) {
    out.clear();
    if (!validBcr1Header(raw)) return false;
    const uint32_t descCount = raw.desc_count;
    if (descCount == 0) return true;
    if (!isBcr2(raw)) {
        if (!raw.desc_codes) return false;
        out.assign(raw.desc_codes, raw.desc_codes + descCount);
        return true;
    }
    if (!raw.debug_blob) return false;
    std::vector<uint8_t> buf;
    if (!loadBlob(raw.debug_blob, raw.debug_raw_size, raw.debug_comp_size, buf)) return false;
    if (buf.size() < 8) return false;
    const uint32_t namePoolBytes = readU32Le(buf.data());
    const uint32_t inlCount = readU32Le(buf.data() + 4);
    const uint64_t need = 8ull + namePoolBytes +
                          static_cast<uint64_t>(descCount) * 24ull +
                          static_cast<uint64_t>(inlCount) * 20ull +
                          static_cast<uint64_t>(raw.range_count) * 24ull;
    if (need != buf.size()) return false;
    const uint8_t* dCodeOff = buf.data() + 8u + namePoolBytes + static_cast<size_t>(descCount) * 20u;
    const auto baseAddr = reinterpret_cast<uintptr_t>(raw.code_addrs);
    out.resize(descCount);
    uint32_t prevOff = 0;
    for (uint32_t i = 0; i < descCount; ++i) {
        prevOff = static_cast<uint32_t>(prevOff + readU32Le(dCodeOff + static_cast<size_t>(i) * 4u));
        if (prevOff == UINT32_MAX) {
            out[i] = nullptr;
        } else {
            if (prevOff > std::numeric_limits<uintptr_t>::max() - baseAddr) {
                out.clear();
                return false;
            }
            out[i] = reinterpret_cast<const void*>(baseAddr + prevOff);
        }
    }
    return true;
}

const MaterializedBcr1* PackedBcr1Table::materialize() {
    std::call_once(once, [this]() {
        if (!raw || !validBcr1Header(*raw) || !raw->debug_blob) return;
        Bcr1Bounds bounds;
        if (!readBcr1Bounds(*raw, bounds)) return;
        std::vector<uint8_t> buf;
        if (!loadBlob(raw->debug_blob, raw->debug_raw_size, raw->debug_comp_size, buf)) return;
        if (buf.size() < 8) return;

        const bool v2 = isBcr2(*raw);
        const uint32_t namePoolBytes = readU32Le(buf.data());
        const uint32_t inlCount = readU32Le(buf.data() + 4);
        const uint64_t need = 8ull + namePoolBytes +
                              static_cast<uint64_t>(raw->desc_count) * (v2 ? 24ull : 20ull) +
                              static_cast<uint64_t>(inlCount) * 20ull +
                              static_cast<uint64_t>(raw->range_count) * 24ull;
        if (need != buf.size()) return;
        if (namePoolBytes == 0 || buf[8u + namePoolBytes - 1u] != '\0') return;

        auto m = std::make_unique<MaterializedBcr1>();
        m->namePool.assign(reinterpret_cast<const char*>(buf.data() + 8u), namePoolBytes);
        size_t off = 8u + namePoolBytes;

        const uint32_t descCount = raw->desc_count;
        if (!v2 && descCount > 0 && !raw->desc_codes) return;
        const uint8_t* dName = buf.data() + off;
        const uint8_t* dFile = dName + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dLine = dFile + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dCol = dLine + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dFlags = dCol + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dCodeOff = v2 ? (dFlags + static_cast<size_t>(descCount) * 4u) : nullptr;
        off += static_cast<size_t>(descCount) * (v2 ? 24u : 20u);

        const auto baseAddr = reinterpret_cast<uintptr_t>(raw->code_addrs);
        uint32_t prevCodeOff = 0;
        m->descs.resize(descCount);
        for (uint32_t i = 0; i < descCount; ++i) {
            const uint32_t nOff = readU32Le(dName + static_cast<size_t>(i) * 4u);
            const uint32_t fIdx = readU32Le(dFile + static_cast<size_t>(i) * 4u);
            if (nOff >= namePoolBytes) return;
            const char* fileStr = "";
            if (fIdx != UINT32_MAX) {
                if (!raw->files || fIdx >= raw->file_count) return;
                fileStr = raw->files[fIdx] ? raw->files[fIdx] : "";
            }
            const void* codePtr = nullptr;
            if (v2) {
                prevCodeOff = static_cast<uint32_t>(
                    prevCodeOff + readU32Le(dCodeOff + static_cast<size_t>(i) * 4u));
                if (prevCodeOff != UINT32_MAX) {
                    if (prevCodeOff > std::numeric_limits<uintptr_t>::max() - baseAddr) return;
                    codePtr = reinterpret_cast<const void*>(baseAddr + prevCodeOff);
                }
            } else {
                codePtr = raw->desc_codes[i];
            }
            m->descs[i] = bronze_fn_desc{
                m->namePool.c_str() + nOff,
                fileStr,
                readU32Le(dLine + static_cast<size_t>(i) * 4u),
                readU32Le(dCol + static_cast<size_t>(i) * 4u),
                readU32Le(dFlags + static_cast<size_t>(i) * 4u),
                codePtr,
            };
        }

        const uint8_t* iDesc = buf.data() + off;
        const uint8_t* iLine = iDesc + static_cast<size_t>(inlCount) * 4u;
        const uint8_t* iCol = iLine + static_cast<size_t>(inlCount) * 4u;
        const uint8_t* iFile = iCol + static_cast<size_t>(inlCount) * 4u;
        const uint8_t* iParent = iFile + static_cast<size_t>(inlCount) * 4u;
        off += static_cast<size_t>(inlCount) * 20u;

        m->inlineFrames.resize(inlCount);
        for (uint32_t i = 0; i < inlCount; ++i) {
            const uint32_t dIdx = readU32Le(iDesc + static_cast<size_t>(i) * 4u);
            if (dIdx >= descCount) return;
            m->inlineFrames[i] = bronze_inline_frame{
                &m->descs[dIdx],
                readU32Le(iLine + static_cast<size_t>(i) * 4u),
                readU32Le(iCol + static_cast<size_t>(i) * 4u),
                readU32Le(iFile + static_cast<size_t>(i) * 4u),
                readU32Le(iParent + static_cast<size_t>(i) * 4u),
            };
        }

        const uint32_t rangeCount = raw->range_count;
        const uint8_t* rDesc = buf.data() + off;
        const uint8_t* rPcChunk = rDesc + static_cast<size_t>(rangeCount) * 4u;
        const uint8_t* rPcFn = rPcChunk + static_cast<size_t>(rangeCount) * 4u;
        const uint8_t* rInlOff = rPcFn + static_cast<size_t>(rangeCount) * 4u;
        const uint8_t* rInlCnt = rInlOff + static_cast<size_t>(rangeCount) * 4u;
        const uint8_t* rFlags = rInlCnt + static_cast<size_t>(rangeCount) * 4u;

        m->ranges.resize(rangeCount);
        for (uint32_t i = 0; i < rangeCount; ++i) {
            const uint32_t dIdx = readU32Le(rDesc + static_cast<size_t>(i) * 4u);
            const uint32_t pcCi = readU32Le(rPcChunk + static_cast<size_t>(i) * 4u);
            const uint32_t pcFi = readU32Le(rPcFn + static_cast<size_t>(i) * 4u);
            const uint32_t iOff = readU32Le(rInlOff + static_cast<size_t>(i) * 4u);
            const uint32_t iCnt = readU32Le(rInlCnt + static_cast<size_t>(i) * 4u);
            uint32_t rflags = readU32Le(rFlags + static_cast<size_t>(i) * 4u);

            const bronze_fn_desc* descPtr = nullptr;
            if (dIdx != UINT32_MAX) {
                if (dIdx >= descCount) return;
                descPtr = &m->descs[dIdx];
            }
            const uint8_t* pcPtr = nullptr;
            uint32_t pcCnt = 0;
            if (pcCi != UINT32_MAX) {
                if (!raw->pc_chunks || pcCi >= raw->pc_chunk_count) return;
                pcPtr = raw->pc_chunks[pcCi];
                pcCnt = pcFi;
                rflags |= BRONZE_CODE_RANGE_PC_CHUNKED;
            }
            const bronze_inline_frame* inlPtr = nullptr;
            if (iCnt > 0) {
                if (static_cast<uint64_t>(iOff) + iCnt > inlCount) return;
                inlPtr = &m->inlineFrames[iOff];
            }
            m->ranges[i] = bronze_code_range{
                bounds.codeAddr[i],
                bounds.codeSize[i],
                pcCnt,
                descPtr,
                pcPtr,
                raw->files,
                raw->file_count,
                0,
                nullptr,
                inlPtr,
                iCnt,
                rflags,
            };
        }
        mat = std::move(m);
    });
    return mat.get();
}

const bronze_code_range* PackedBcr1Table::rangeAt(uint32_t idx) {
    const MaterializedBcr1* m = materialize();
    if (!m || idx >= m->ranges.size()) return nullptr;
    return &m->ranges[idx];
}

uint32_t PcChunkCache::readU32Le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

namespace {

bool readVarBounded(const uint8_t* data, size_t& pos, size_t end, uint64_t& out) noexcept {
    uint64_t v = 0;
    for (int shift = 0;; shift += 7) {
        if (pos >= end) return false;
        const uint8_t b = data[pos++];
        if (shift == 63 && (b & 0xFEu) != 0) return false;
        v |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            out = v;
            return true;
        }
    }
}

bool indexPcChunkV2(InflatedPcChunk& ch) {
    const uint32_t rawSize = static_cast<uint32_t>(ch.data.size());
    if (ch.pcShift > 3 || rawSize < 32u) return false;
    const uint8_t* d = ch.data.data();
    const uint32_t totalEntries = PcChunkCache::readU32Le(d + 0);
    const uint32_t offFnCounts = PcChunkCache::readU32Le(d + 4);
    const uint32_t offDeltaPc = PcChunkCache::readU32Le(d + 8);
    const uint32_t offFlags = PcChunkCache::readU32Le(d + 12);
    const uint32_t offDeltaLine = PcChunkCache::readU32Le(d + 16);
    const uint32_t offCol = PcChunkCache::readU32Le(d + 20);
    const uint32_t offFile = PcChunkCache::readU32Le(d + 24);
    const uint32_t offFrame = PcChunkCache::readU32Le(d + 28);
    if (totalEntries < ch.fnCount || offFnCounts != 32u ||
        !(offFnCounts <= offDeltaPc && offDeltaPc <= offFlags && offFlags <= offDeltaLine &&
          offDeltaLine <= offCol && offCol <= offFile && offFile <= offFrame && offFrame <= rawSize) ||
        static_cast<uint64_t>(offDeltaLine - offFlags) != static_cast<uint64_t>(totalEntries)) {
        return false;
    }
    ch.totalEntries = totalEntries;
    ch.offDeltaPc = offDeltaPc;
    ch.offFlags = offFlags;
    ch.offDeltaLine = offDeltaLine;
    ch.offCol = offCol;
    ch.offFile = offFile;
    ch.offFrame = offFrame;
    ch.v2Slices.reserve(ch.fnCount);

    size_t pFn = offFnCounts;
    size_t pDpc = offDeltaPc;
    size_t pDl = offDeltaLine;
    size_t pCol = offCol;
    size_t pFile = offFile;
    size_t pFrame = offFrame;
    uint32_t entryCursor = 0;
    const uint64_t maxDpc = static_cast<uint64_t>(UINT32_MAX >> ch.pcShift);

    for (uint32_t f = 0; f < ch.fnCount; ++f) {
        uint64_t cnt64 = 0;
        if (!readVarBounded(d, pFn, offDeltaPc, cnt64)) return false;
        if (cnt64 == 0 || cnt64 > static_cast<uint64_t>(totalEntries - entryCursor)) return false;
        const uint32_t cnt = static_cast<uint32_t>(cnt64);
        ch.v2Slices.push_back(V2FnSlice{
            cnt,
            entryCursor,
            static_cast<uint32_t>(pDpc),
            static_cast<uint32_t>(pDl),
            static_cast<uint32_t>(pCol),
            static_cast<uint32_t>(pFile),
            static_cast<uint32_t>(pFrame),
        });
        uint32_t pcAccum = 0;
        for (uint32_t e = 0; e < cnt; ++e) {
            uint64_t dpc = 0, tmp = 0;
            if (!readVarBounded(d, pDpc, offFlags, dpc) || dpc > maxDpc) return false;
            const uint32_t dpcShifted = static_cast<uint32_t>(dpc << ch.pcShift);
            if (dpcShifted > UINT32_MAX - pcAccum) return false;
            pcAccum += dpcShifted;
            const uint8_t fl = d[offFlags + entryCursor + e];
            if ((fl & 0xF0u) != 0) return false;
            if ((fl & 0x08u) && !readVarBounded(d, pDl, offCol, tmp)) return false;
            if ((fl & 0x04u) && !readVarBounded(d, pCol, offFile, tmp)) return false;
            if ((fl & 0x01u) && !readVarBounded(d, pFile, offFrame, tmp)) return false;
            if ((fl & 0x02u) && !readVarBounded(d, pFrame, rawSize, tmp)) return false;
        }
        entryCursor += cnt;
    }
    return entryCursor == totalEntries && pFn == offDeltaPc && pDpc == offFlags &&
           pDl == offCol && pCol == offFile && pFile == offFrame && pFrame == rawSize;
}

}  // namespace

bool lookupPcChunkV2(const InflatedPcChunk& chunk, uint32_t fnIdx,
                     uint32_t pcOffset, bronze_pc_entry& out) noexcept {
    if (chunk.version != PcChunkCache::kVersionV2 || chunk.pcShift > 3 || fnIdx >= chunk.v2Slices.size()) {
        return false;
    }
    const V2FnSlice& s = chunk.v2Slices[fnIdx];
    const uint8_t* d = chunk.data.data();
    size_t pDpc = s.offDeltaPc;
    size_t pDl = s.offDeltaLine;
    size_t pCol = s.offCol;
    size_t pFile = s.offFile;
    size_t pFrame = s.offFrame;
    const uint64_t maxDpc = static_cast<uint64_t>(UINT32_MAX >> chunk.pcShift);
    bronze_pc_entry cur{};
    bool found = false;
    for (uint32_t i = 0; i < s.count; ++i) {
        uint64_t dpc = 0, zl = 0, col = 0, file = 0, frame = 0;
        if (!readVarBounded(d, pDpc, chunk.offFlags, dpc) || dpc > maxDpc) break;
        const uint32_t dpcShifted = static_cast<uint32_t>(dpc << chunk.pcShift);
        if (dpcShifted > UINT32_MAX - cur.pc_offset) break;
        const uint32_t nextPc = cur.pc_offset + dpcShifted;
        if (nextPc > pcOffset) break;
        cur.pc_offset = nextPc;
        const uint8_t fl = d[chunk.offFlags + s.entryStart + i];
        if ((fl & 0x08u)) {
            if (!readVarBounded(d, pDl, chunk.offCol, zl)) break;
            const uint64_t delta = (zl >> 1) ^ (0ull - (zl & 1ull));
            cur.line = static_cast<uint32_t>(static_cast<uint64_t>(cur.line) + delta);
        }
        if ((fl & 0x04u)) {
            if (!readVarBounded(d, pCol, chunk.offFile, col)) break;
            cur.col = static_cast<uint32_t>(col);
        }
        if ((fl & 0x01u)) {
            if (!readVarBounded(d, pFile, chunk.offFrame, file)) break;
            cur.file = static_cast<uint32_t>(file);
        }
        if ((fl & 0x02u)) {
            if (!readVarBounded(d, pFrame, chunk.data.size(), frame)) break;
            cur.inline_frame = static_cast<uint32_t>(frame);
        }
        out = cur;
        found = true;
    }
    return found;
}

std::shared_ptr<const InflatedPcChunk> PcChunkCache::get(const uint8_t* chunk) {
    if (!chunk) return nullptr;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (auto it = cache.find(chunk); it != cache.end()) return it->second;
    }
    const uint32_t magic = readU32Le(chunk);
    const uint32_t version = readU32Le(chunk + 4);
    const uint8_t codec = chunk[8];
    const uint8_t pcShift = chunk[9];
    const uint32_t fnCount = readU32Le(chunk + 12);
    const uint32_t rawSize = readU32Le(chunk + 16);
    const uint32_t compSize = readU32Le(chunk + 20);
    if (magic != kMagic || (version != kVersion && version != kVersionV2) || fnCount == 0 ||
        rawSize == 0 || rawSize > support::deflate::kMaxInflateSourceBytes) {
        return nullptr;
    }
    if (version == kVersion && static_cast<uint64_t>(fnCount) * 8u > rawSize) return nullptr;
    if (version == kVersionV2 && (pcShift > 3 || rawSize < 32u)) return nullptr;

    auto fresh = std::make_shared<InflatedPcChunk>();
    fresh->version = version;
    fresh->pcShift = version == kVersionV2 ? pcShift : 0;
    fresh->fnCount = fnCount;
    const uint8_t* payload = chunk + kHeaderSize;
    if (codec == 0) {
        if (compSize != rawSize) return nullptr;
        fresh->data.assign(payload, payload + rawSize);
    } else if (codec == 1) {
        if (compSize == 0) return nullptr;
        fresh->data.reserve(std::min<size_t>(rawSize, 1u << 20));
        support::deflate::Inflater inf(support::deflate::DeflateFormat::Raw);
        inf.setMaxOutput(rawSize);
        std::string err;
        if (!inf.push(payload, compSize, fresh->data, err) || !inf.finish(fresh->data, err) ||
            fresh->data.size() != rawSize) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    if (version == kVersionV2 && !indexPcChunkV2(*fresh)) return nullptr;
    std::lock_guard<std::mutex> lock(mu);
    return cache.emplace(chunk, std::move(fresh)).first->second;
}

void PcChunkCache::evict(const std::vector<const uint8_t*>& ptrs) {
    if (ptrs.empty()) return;
    std::lock_guard<std::mutex> lock(mu);
    for (const uint8_t* p : ptrs) cache.erase(p);
}

PcChunkCache& pcChunks() {
    static auto* c = new PcChunkCache();
    return *c;
}

}  // namespace bronze::runtime
