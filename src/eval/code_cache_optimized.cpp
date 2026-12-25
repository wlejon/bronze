// `<key>.bzo`: the optimized program of a native module that is not finished.
//
// A large app's module takes minutes to build and an app may be open for half
// of one. What is compiled stays (sharedBronzeFunctionCache), so a build that
// was stopped goes on from there, but only once it has the same optimized
// functions again, which are most of the build's time before the first of
// them is compiled. Stored here, the next build begins with them. The file
// goes when the module is there, or its entry changes.

#include "eval/code_cache_internal.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "abi/bronze_abi.h"
#include "eval/code_cache.h"
#include "il/serialize.h"

namespace bronze::eval::cache::detail {

namespace {

constexpr uint32_t kOptimizedMagic = 0x315A4F42u;  // "BOZ1"
constexpr size_t kOptimizedHeader = 48;

std::filesystem::path optimizedFile(const std::string& dir, const Digest& key) {
    return std::filesystem::path(dir) / (key.hex() + kOptimizedExt);
}

}  // namespace

bool loadOptimized(const std::string& dir, const Digest& key, uint64_t bzcChecksum, size_t warmNames,
                   il::Module& out) {
    std::string bytes;
    if (!readWholeFile(optimizedFile(dir, key), bytes) || bytes.size() < kOptimizedHeader) return false;
    Cursor h(std::string_view(bytes).substr(0, kOptimizedHeader));
    const uint32_t magic = h.u32(), version = h.u32(), abi = h.u32(), retains = h.u32();
    const uint64_t entry = h.u64(), names = h.u64(), size = h.u64(), checksum = h.u64();
    const std::string_view payload = std::string_view(bytes).substr(kOptimizedHeader);
    if (magic != kOptimizedMagic || version != kVersion || abi != BRONZE_ABI_FINGERPRINT || entry != bzcChecksum ||
        size != payload.size() || hashBytes(payload).lo != checksum) {
        return false;
    }
    // What the program has been seen to run decides what is compiled well.
    // Runs since then that found much more are worth optimizing again.
    if (warmNames > names + names / 20) return false;
    Cursor c(payload);
    std::vector<std::string_view> texts(c.count(8));
    for (std::string_view& t : texts) t = c.str();
    const std::string_view il = c.str();
    std::string err;
    if (!c.ok() || !c.atEnd() || !il::deserializeModule(il, out, err) || out.sourceFiles.size() != texts.size()) {
        return false;
    }
    il::attachSources(out, texts, retains != 0);
    return true;
}

void storeOptimized(const std::string& dir, uint64_t maxBytes, const Digest& key, uint64_t bzcChecksum,
                    size_t warmNames, const il::Module& module, const std::vector<std::string>& texts,
                    bool retainTexts) {
    if (texts.size() != module.sourceFiles.size()) return;
    std::string payload;
    putU64(payload, texts.size());
    for (const std::string& t : texts) putStr(payload, t);
    putStr(payload, il::serializeModule(module));
    std::string header;
    putU32(header, kOptimizedMagic);
    putU32(header, kVersion);
    putU32(header, BRONZE_ABI_FINGERPRINT);
    putU32(header, retainTexts ? 1 : 0);
    putU64(header, bzcChecksum);
    putU64(header, warmNames);
    putU64(header, payload.size());
    putU64(header, hashBytes(payload).lo);

    static std::atomic<uint64_t> counter{0};
    std::error_code ec;
    const std::filesystem::path tmp =
        std::filesystem::path(dir) / (key.hex() + ".tmpo" + std::to_string(processId()) + "_" +
                                      std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write(header.data(), static_cast<std::streamsize>(header.size()));
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.close();
        if (!out) {
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    protectKey(dir, key.hex());
    std::filesystem::rename(tmp, optimizedFile(dir, key), ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return;
    }
    requestTrim(dir, maxBytes, key.hex(), diskBytes(header.size() + payload.size()));
}

void dropOptimized(const std::string& dir, const Digest& key) {
    std::error_code ec;
    std::filesystem::remove(optimizedFile(dir, key), ec);
}

}  // namespace bronze::eval::cache::detail
