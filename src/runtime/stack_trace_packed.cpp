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

bool validBcr1Header(const bronze_packed_code_table& raw) noexcept {
    return raw.magic == BRONZE_PACKED_CODE_TABLE_MAGIC &&
           raw.version == BRONZE_PACKED_CODE_TABLE_VER &&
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
    const uint64_t expected = static_cast<uint64_t>(raw.range_count) * 12u;
    if (raw.bounds_raw_size != expected) return false;
    std::vector<uint8_t> buf;
    if (!loadBlob(raw.bounds_blob, raw.bounds_raw_size, raw.bounds_comp_size, buf)) return false;
    const uint32_t n = raw.range_count;
    out.codeSize.resize(n);
    out.smChunkIdx.resize(n);
    out.smFnIdx.resize(n);
    const uint8_t* p0 = buf.data();
    const uint8_t* p1 = p0 + static_cast<size_t>(n) * 4u;
    const uint8_t* p2 = p1 + static_cast<size_t>(n) * 4u;
    for (uint32_t i = 0; i < n; ++i) {
        out.codeSize[i] = readU32Le(p0 + static_cast<size_t>(i) * 4u);
        out.smChunkIdx[i] = readU32Le(p1 + static_cast<size_t>(i) * 4u);
        out.smFnIdx[i] = readU32Le(p2 + static_cast<size_t>(i) * 4u);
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

        const uint32_t namePoolBytes = readU32Le(buf.data());
        const uint32_t inlCount = readU32Le(buf.data() + 4);
        const uint64_t need = 8ull + namePoolBytes +
                              static_cast<uint64_t>(raw->desc_count) * 20ull +
                              static_cast<uint64_t>(inlCount) * 20ull +
                              static_cast<uint64_t>(raw->range_count) * 24ull;
        if (need != buf.size()) return;
        if (namePoolBytes == 0 || buf[8u + namePoolBytes - 1u] != '\0') return;

        auto m = std::make_unique<MaterializedBcr1>();
        m->namePool.assign(reinterpret_cast<const char*>(buf.data() + 8u), namePoolBytes);
        size_t off = 8u + namePoolBytes;

        const uint32_t descCount = raw->desc_count;
        if (descCount > 0 && !raw->desc_codes) return;
        const uint8_t* dName = buf.data() + off;
        const uint8_t* dFile = dName + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dLine = dFile + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dCol = dLine + static_cast<size_t>(descCount) * 4u;
        const uint8_t* dFlags = dCol + static_cast<size_t>(descCount) * 4u;
        off += static_cast<size_t>(descCount) * 20u;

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
            m->descs[i] = bronze_fn_desc{
                m->namePool.c_str() + nOff,
                fileStr,
                readU32Le(dLine + static_cast<size_t>(i) * 4u),
                readU32Le(dCol + static_cast<size_t>(i) * 4u),
                readU32Le(dFlags + static_cast<size_t>(i) * 4u),
                raw->desc_codes[i],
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
                raw->code_addrs[i],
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

std::shared_ptr<const InflatedPcChunk> PcChunkCache::get(const uint8_t* chunk) {
    if (!chunk) return nullptr;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (auto it = cache.find(chunk); it != cache.end()) return it->second;
    }
    const uint32_t magic = readU32Le(chunk);
    const uint32_t version = readU32Le(chunk + 4);
    const uint8_t codec = chunk[8];
    const uint32_t fnCount = readU32Le(chunk + 12);
    const uint32_t rawSize = readU32Le(chunk + 16);
    const uint32_t compSize = readU32Le(chunk + 20);
    if (magic != kMagic || version != kVersion || fnCount == 0 ||
        rawSize == 0 || rawSize > support::deflate::kMaxInflateSourceBytes ||
        static_cast<uint64_t>(fnCount) * 8u > rawSize) {
        return nullptr;
    }
    auto fresh = std::make_shared<InflatedPcChunk>();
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
