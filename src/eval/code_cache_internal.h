#pragma once

// Internal helpers shared across code_cache.cpp, code_cache_trim.cpp, and
// code_cache_native.cpp so every file stays well under 1,000 lines.

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "eval/code_cache.h"
#include "il/serialize.h"

namespace bronze::eval::cache::detail {

constexpr uint32_t kMagic = 0x315A4342u;  // "BCZ1"
constexpr uint32_t kCacheLayout = 5;      // bumped with what a payload or its key holds
constexpr uint32_t kVersion = (kCacheLayout << 16) | il::kFormatVersion;
constexpr size_t kHeaderSize = 48;
constexpr const char* kExt = ".bzc";
constexpr const char* kWarmExt = ".bzw";
constexpr const char* kOptimizedExt = ".bzo";
constexpr uint64_t kFileByDigest = 0;
constexpr uint64_t kFileEmbedded = 1;

#if defined(_WIN32)
constexpr const char* kNativeModExt = ".mod.dll";
#elif defined(__APPLE__)
constexpr const char* kNativeModExt = ".mod.dylib";
#else
constexpr const char* kNativeModExt = ".mod.so";
#endif

using KeyName = std::array<char, 32>;

void putU32(std::string& out, uint32_t v);
void putU64(std::string& out, uint64_t v);
void putStr(std::string& out, std::string_view s);

class Cursor {
public:
    explicit Cursor(std::string_view b) : b_(b) {}
    bool ok() const { return ok_; }
    uint32_t u32();
    uint64_t u64();
    std::string_view str();
    size_t count(size_t minBytes);
    bool atEnd() const { return pos_ == b_.size(); }

private:
    bool take(size_t n);
    std::string_view b_;
    size_t pos_ = 0;
    bool ok_ = true;
};

struct FileRef {
    std::string_view name;
    bool embedded = false;
    Digest digest;
    std::string_view text;
};

struct Provenance {
    std::vector<FileRef> files;
    modules::DependencyLog deps;
};

bool readWholeFile(const std::filesystem::path& path, std::string& out);
void putProvenance(std::string& payload, const SourceSet& sources, const modules::DependencyLog& deps);
bool readProvenance(Cursor& c, Provenance& out);
bool verifyProvenance(const Provenance& p, std::string_view entryText,
                      const std::vector<modules::ModuleRoot>& moduleRoots, SourceSet* out, std::string& why);
std::filesystem::path entryFile(const std::string& dir, const Digest& key);
std::filesystem::path nativeModuleFile(const std::string& dir, const Digest& key);
std::vector<std::string> bronzeEnvironment();
uint64_t processId();
uint64_t diskBytes(uint64_t size);
bool keyOfName(const std::string& name, const char* ext, KeyName& key);
std::filesystem::path cacheFile(const std::string& dir, const KeyName& key, const char* ext);

void protectKey(const std::string& dir, const std::string& keep);
// `<key>.bzo` (code_cache_optimized.cpp): the optimized program of a native module that is not finished,
// for the build that goes on with it. `warmNames`: how long the warm list was that it was optimized by.
bool loadOptimized(const std::string& dir, const Digest& key, uint64_t bzcChecksum, size_t warmNames,
                   il::Module& out);
void storeOptimized(const std::string& dir, uint64_t maxBytes, const Digest& key, uint64_t bzcChecksum,
                    size_t warmNames, const il::Module& module, const std::vector<std::string>& texts,
                    bool retainTexts);
void dropOptimized(const std::string& dir, const Digest& key);
void requestTrim(const std::string& dir, uint64_t maxBytes, const std::string& keep, uint64_t storedBytes);

// Reads and verifies an entry's header checksum against `expectedKey`.
bool readBzcChecksum(const std::filesystem::path& bzcPath, const Digest& expectedKey, uint64_t& outChecksum);

// Validates `<dir>/<key>.bzc` and checks whether `<dir>/<key>.mod.<ext>` is
// present and valid (matching ABI fingerprint + entry symbol) without keeping
// the native image mapped.
bool inspectEntry(const std::string& dir, const Digest& key, std::string_view entryText,
                  const std::vector<modules::ModuleRoot>& moduleRoots,
                  const modules::ModuleAccessCheck& accessCheck, uint64_t& outChecksum,
                  std::vector<std::string>& outFilesRead, bool& outHasValidNative, std::string& why);

}  // namespace bronze::eval::cache::detail
