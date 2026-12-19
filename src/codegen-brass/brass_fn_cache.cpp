#include "codegen-brass/brass_fn_cache.h"

#include <brass/cache/artifact_cache.hpp>

#include <cstdlib>
#include <cstring>
#include <filesystem>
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

    // Never destroyed, nor is one that another directory took over from: a
    // compile on another thread may still be storing through it as the process
    // exits. (Destroyed, its directory is empty, and the entry would be
    // written to the current one.)
    struct Shared {
        std::mutex mu;
        std::filesystem::path dir;
        brass::cache::ArtifactCache* cache = nullptr;
    };
    static auto* shared = new Shared;

    std::lock_guard<std::mutex> lock(shared->mu);
    if (!shared->cache || shared->dir != dir) {
        shared->dir = dir;
        shared->cache = new brass::cache::ArtifactCache(dir, kDefaultFnCacheMaxBytes,
                                                        /*shard_subdirs=*/true);
    }
    return shared->cache;
}

}  // namespace bronze::codegen
