#pragma once

namespace brass::cache {
class ArtifactCache;
}

namespace bronze::codegen {

// Process-shared on-disk per-function Brass codegen cache.
// Returns nullptr when disabled via BRONZE_NO_CACHE=1 or BRONZE_FN_CACHE=0.
// Respects BRONZE_FN_CACHE_DIR (defaulting to brass::cache::default_cache_dir("bronze", "fn-cache")).
brass::cache::ArtifactCache* sharedBronzeFunctionCache();

}  // namespace bronze::codegen
