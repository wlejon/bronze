#include "runtime/fn_source.h"

#include <atomic>
#include <unordered_map>

#include "runtime/rt_state.h"
#include "runtime/stack_trace.h"

namespace bronze::runtime {

namespace {

struct SourceSlice {
    const char* text;
    uint32_t begin;
    uint32_t length;
    uint32_t fileLength;
    uint64_t epoch;
};

// thread_local, like every other module-registration table in the runtime: a
// process can run more than one bronze thread, each with its own runtime, and
// each one's module init registers what its own modules hold. The DATA is
// immutable read-only image bytes either way, so the duplication is one map
// entry per function per thread and nothing more.
thread_local std::unordered_map<const void*, SourceSlice> g_fnSources;
std::atomic<FnSourceFallback> g_fnSourceFallback{nullptr};
std::atomic<FileTextFallback> g_fileTextFallback{nullptr};

bool findSource(const void* code, std::string_view& file, uint32_t& begin, uint32_t& length) {
    if (auto it = g_fnSources.find(code); it != g_fnSources.end()) {
        file = std::string_view(it->second.text, it->second.fileLength);
        begin = it->second.begin;
        length = it->second.length;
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
}

void rtTeardownThreadFnSources() {
    g_fnSources.clear();
    g_fnSources.rehash(0);
}

extern "C" void bronze_register_fn_sources(const char* text, uint32_t textLen,
                                           const uint64_t* entries, uint32_t count) {
    if (!text || !entries) return;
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
        if (begin > textLen || length > textLen - begin) continue;
        g_fnSources.insert_or_assign(reinterpret_cast<const void*>(static_cast<uintptr_t>(code)),
                                     SourceSlice{text, begin, length, textLen, epoch});
    }
}

}  // namespace bronze::runtime
