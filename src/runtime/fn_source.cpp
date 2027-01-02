#include "runtime/fn_source.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "runtime/rt_state.h"
#include "runtime/stack_trace.h"
#include "runtime/stack_trace_packed.h"
#include "support/deflate.h"

namespace bronze::runtime {

namespace {

struct SourceTextEntry {
    const char* text;
    uint32_t textLen;
    uint32_t pad;
};

struct SourceSlice {
    const char* text;
    uint32_t begin;
    uint32_t length;
    uint32_t fileLength;
    uint32_t compLen;  // 0 = raw UTF-8; >0 = 4-byte LE rawLen + raw deflate stream
    uint64_t epoch;
};

struct PendingSourceMap {
    const SourceTextEntry* texts;
    uint32_t fileCount;
    const bronze_packed_code_table* table;
    const uint8_t* blob;
    uint64_t epoch;
};

struct InflatedSource {
    std::unique_ptr<std::string> data;
    uint64_t epoch;
};

thread_local std::unordered_map<const void*, SourceSlice> g_fnSources;
thread_local std::unordered_map<const char*, InflatedSource> g_inflatedSources;
thread_local std::vector<PendingSourceMap> g_pendingSourceMaps;
std::atomic<FnSourceFallback> g_fnSourceFallback{nullptr};
std::atomic<FileTextFallback> g_fileTextFallback{nullptr};

uint32_t readU32Le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void materializePendingSourceMaps() {
    if (g_pendingSourceMaps.empty()) return;
    std::vector<PendingSourceMap> pending = std::move(g_pendingSourceMaps);
    g_pendingSourceMaps.clear();
    for (const PendingSourceMap& pm : pending) {
        if (!pm.texts || !pm.table || !pm.table->desc_codes || !pm.blob) continue;
        const uint32_t entryCount = readU32Le(pm.blob);
        const uint32_t rawSize = readU32Le(pm.blob + 4);
        const uint32_t compSize = readU32Le(pm.blob + 8);
        if (entryCount == 0 || static_cast<uint64_t>(entryCount) * 16ull != rawSize ||
            rawSize > support::deflate::kMaxInflateSourceBytes) {
            continue;
        }
        std::string rawBuf;
        const uint8_t* rawPtr = pm.blob + 12;
        if (compSize > 0) {
            if (!support::deflate::inflateRawExact(rawPtr, compSize, rawSize, rawBuf)) continue;
            rawPtr = reinterpret_cast<const uint8_t*>(rawBuf.data());
        }
        const uint8_t* pFile = rawPtr;
        const uint8_t* pDesc = pFile + static_cast<size_t>(entryCount) * 4u;
        const uint8_t* pBegin = pDesc + static_cast<size_t>(entryCount) * 4u;
        const uint8_t* pLen = pBegin + static_cast<size_t>(entryCount) * 4u;
        for (uint32_t i = 0; i < entryCount; ++i) {
            const uint32_t fi = readU32Le(pFile + static_cast<size_t>(i) * 4u);
            const uint32_t di = readU32Le(pDesc + static_cast<size_t>(i) * 4u);
            const uint32_t begin = readU32Le(pBegin + static_cast<size_t>(i) * 4u);
            const uint32_t length = readU32Le(pLen + static_cast<size_t>(i) * 4u);
            if (fi >= pm.fileCount || di >= pm.table->desc_count) continue;
            const SourceTextEntry& te = pm.texts[fi];
            if (!te.text) continue;
            const bool isCompressed = (te.textLen & support::deflate::kCompressedSourceFlag) != 0;
            uint32_t fileRawLen = 0;
            uint32_t fileCompLen = 0;
            if (isCompressed) {
                fileCompLen = te.textLen & ~support::deflate::kCompressedSourceFlag;
                if (fileCompLen < 4) continue;
                fileRawLen = readU32Le(reinterpret_cast<const uint8_t*>(te.text));
                if (fileRawLen >= support::deflate::kCompressedSourceFlag ||
                    fileRawLen > support::deflate::kMaxInflateSourceBytes) continue;
            } else {
                fileRawLen = te.textLen;
            }
            if (begin > fileRawLen || length > fileRawLen - begin) continue;
            const void* code = pm.table->desc_codes[di];
            if (!code) continue;
            g_fnSources.insert_or_assign(
                code, SourceSlice{te.text, begin, length, fileRawLen, fileCompLen, pm.epoch});
        }
    }
}

bool findSource(const void* code, std::string_view& file, uint32_t& begin, uint32_t& length) {
    materializePendingSourceMaps();
    if (auto it = g_fnSources.find(code); it != g_fnSources.end()) {
        const SourceSlice& s = it->second;
        if (s.compLen == 0) {
            file = std::string_view(s.text, s.fileLength);
        } else {
            auto cit = g_inflatedSources.find(s.text);
            if (cit == g_inflatedSources.end()) {
                auto buf = std::make_unique<std::string>();
                if (!support::deflate::inflateRawExact(
                        reinterpret_cast<const uint8_t*>(s.text + 4), s.compLen - 4, s.fileLength, *buf)) {
                    return false;
                }
                cit = g_inflatedSources.emplace(s.text, InflatedSource{std::move(buf), s.epoch}).first;
            }
            file = *cit->second.data;
        }
        begin = s.begin;
        length = s.length;
        return true;
    }
    const auto cb = g_fnSourceFallback.load(std::memory_order_acquire);
    return cb && cb(code, file, begin, length);
}

}  // namespace

void setFnSourceFallback(FnSourceFallback cb) {
    g_fnSourceFallback.store(cb, std::memory_order_release);
}

std::string_view rtFunctionSourceText(const void* code) {
    std::string_view file;
    uint32_t begin = 0, length = 0;
    return findSource(code, file, begin, length) ? file.substr(begin, length) : std::string_view{};
}

uint32_t rtFunctionSourceBegin(const void* code) {
    std::string_view file;
    uint32_t begin = 0, length = 0;
    return findSource(code, file, begin, length) ? begin : 0;
}

std::string_view rtFunctionFileText(const void* code) {
    std::string_view file;
    uint32_t begin = 0, length = 0;
    return findSource(code, file, begin, length) ? file : std::string_view{};
}

void setFileTextFallback(FileTextFallback cb) { g_fileTextFallback.store(cb, std::memory_order_release); }

std::string_view rtFileText(const char* file) {
    if (!file) return {};
    std::string_view text;
    if (auto cb = g_fileTextFallback.load(std::memory_order_acquire); cb && cb(file, text)) return text;
    materializePendingSourceMaps();
    const bronze_fn_desc* d = rtDescInFile(file, [](const void* code) { return g_fnSources.count(code) != 0; });
    return d ? rtFunctionFileText(d->code) : std::string_view{};
}

void rtDropModuleFnSources(uint64_t epoch) {
    if (epoch == 0) return;
    std::erase_if(g_pendingSourceMaps, [epoch](const PendingSourceMap& pm) { return pm.epoch == epoch; });
    std::erase_if(g_fnSources, [epoch](const auto& kv) { return kv.second.epoch == epoch; });
    std::erase_if(g_inflatedSources, [epoch](const auto& kv) { return kv.second.epoch == epoch; });
}

void rtTeardownThreadFnSources() {
    g_pendingSourceMaps.clear();
    g_pendingSourceMaps.shrink_to_fit();
    g_fnSources.clear();
    g_fnSources.rehash(0);
    g_inflatedSources.clear();
    g_inflatedSources.rehash(0);
}

extern "C" void bronze_register_fn_source_map(const void* texts, uint32_t fileCount,
                                              const void* ranges, uint32_t rangeCount,
                                              const void* blob) {
    if (!texts || fileCount == 0 || !blob) return;
    const bronze_packed_code_table* tbl = asPackedCodeTable(ranges, rangeCount);
    if (!tbl || !tbl->desc_codes) return;
    const uint64_t epoch = rtCurrentModuleEpoch();
    g_pendingSourceMaps.push_back(PendingSourceMap{
        static_cast<const SourceTextEntry*>(texts),
        fileCount,
        tbl,
        static_cast<const uint8_t*>(blob),
        epoch,
    });
}

}  // namespace bronze::runtime
