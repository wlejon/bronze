#include "codegen-brass/brass_fn_cache.h"

#include <brass/cache/artifact_cache.hpp>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

namespace bronze::codegen {

namespace {

constexpr uint64_t kDefaultFnCacheMaxBytes = 1024ULL * 1024 * 1024;  // 1 GiB

bool envFlagTrue(const char* name) {
    const char* v = std::getenv(name);
    return v && (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0 || std::strcmp(v, "TRUE") == 0);
}

bool envFlagFalse(const char* name) {
    const char* v = std::getenv(name);
    return v && (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0 || std::strcmp(v, "FALSE") == 0);
}

}  // namespace

brass::cache::ArtifactCache* sharedBronzeFunctionCache() {
    if (envFlagTrue("BRONZE_NO_CACHE") || envFlagFalse("BRONZE_FN_CACHE")) {
        return nullptr;
    }
    const std::filesystem::path dir =
        brass::cache::default_cache_dir("bronze", "fn-cache", "BRONZE_FN_CACHE_DIR");
    if (dir.empty()) return nullptr;

    static std::mutex s_mu;
    static std::filesystem::path s_dir;
    static std::unique_ptr<brass::cache::ArtifactCache> s_cache;

    std::lock_guard<std::mutex> lock(s_mu);
    if (!s_cache || s_dir != dir) {
        s_dir = dir;
        s_cache = std::make_unique<brass::cache::ArtifactCache>(dir, kDefaultFnCacheMaxBytes,
                                                                /*shard_subdirs=*/true);
    }
    return s_cache.get();
}

}  // namespace bronze::codegen
