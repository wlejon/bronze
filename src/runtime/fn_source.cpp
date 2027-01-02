#include "runtime/fn_source.h"

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>

#include "runtime/rt_state.h"
#include "runtime/stack_trace.h"
#include "support/deflate.h"

namespace bronze::runtime {

namespace {

struct SourceSlice {
    const char* text;
    uint32_t begin;
    uint32_t length;
    uint32_t fileLength;
    uint32_t compLen;  // 0 = raw UTF-8; >0 = 4-byte LE rawLen + raw deflate stream
    uint64_t epoch;
};

struct InflatedSource {
    std::unique_ptr<std::string> data;
    uint64_t epoch;
};

// thread_local, like every other module-registration table in the runtime: a
// process can run more than one bronze thread, each with its own runtime, and
// each one's module init registers what its own modules hold. The DATA is
// immutable read-only image bytes either way, so the duplication is one map
// entry per function per thread and nothing more.
thread_local std::unordered_map<const void*, SourceSlice> g_fnSources;
thread_local std::unordered_map<const char*, InflatedSource> g_inflatedSources;
std::atomic<FnSourceFallback> g_fnSourceFallback{nullptr};
std::atomic<FileTextFallback> g_fileTextFallback{nullptr};

bool findSource(const void* code, std::string_view& file, uint32_t& begin, uint32_t& length) {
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
    const bronze_fn_desc* d = rtDescInFile(file, [](const void* code) { return g_fnSources.count(code) != 0; });
    return d ? rtFunctionFileText(d->code) : std::string_view{};
}

void rtDropModuleFnSources(uint64_t epoch) {
    if (epoch == 0) return;
    std::erase_if(g_fnSources, [epoch](const auto& kv) { return kv.second.epoch == epoch; });
    std::erase_if(g_inflatedSources, [epoch](const auto& kv) { return kv.second.epoch == epoch; });
}

void rtTeardownThreadFnSources() {
    g_fnSources.clear();
    g_fnSources.rehash(0);
    g_inflatedSources.clear();
    g_inflatedSources.rehash(0);
}

extern "C" void bronze_register_fn_sources(const char* text, uint32_t textLen,
                                           const uint64_t* entries, uint32_t count) {
    if (!text || !entries) return;
    const bool isCompressed = (textLen & support::deflate::kCompressedSourceFlag) != 0;
    uint32_t rawLen = 0;
    uint32_t compLen = 0;
    if (isCompressed) {
        compLen = textLen & ~support::deflate::kCompressedSourceFlag;
        if (compLen < 4) return;
        const auto* u = reinterpret_cast<const uint8_t*>(text);
        rawLen = static_cast<uint32_t>(u[0]) |
                 (static_cast<uint32_t>(u[1]) << 8) |
                 (static_cast<uint32_t>(u[2]) << 16) |
                 (static_cast<uint32_t>(u[3]) << 24);
        if (rawLen >= support::deflate::kCompressedSourceFlag ||
            rawLen > support::deflate::kMaxInflateSourceBytes) return;
    } else {
        rawLen = textLen;
    }
    const uint64_t epoch = rtCurrentModuleEpoch();
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t code = entries[i * 2];
        const uint64_t range = entries[i * 2 + 1];
        const uint32_t begin = static_cast<uint32_t>(range >> 32);
        const uint32_t length = static_cast<uint32_t>(range);
        // A range past the end of its own file would slice image bytes that
        // are not this file's. It cannot happen from a build of this compiler
        // — lowering takes both offsets from one parsed span — so the check is
        // against a MISMATCHED pair of module and runtime, where dropping the
        // entry leaves `toString` reporting a missing one rather than handing
        // back neighbouring rodata.
        if (begin > rawLen || length > rawLen - begin) continue;
        g_fnSources.insert_or_assign(reinterpret_cast<const void*>(static_cast<uintptr_t>(code)),
                                     SourceSlice{text, begin, length, rawLen, compLen, epoch});
    }
}

}  // namespace bronze::runtime
