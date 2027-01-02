#include "eval/code_cache_internal.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <system_error>
#include <thread>
#include <unordered_set>

#include <brass/brass.hpp>
#include <brass/target/host_cpu.hpp>
#include <brass/target/target.hpp>

#include "abi/bronze_abi.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"
#include "il/serialize.h"
#include "selfhost/selfhost_library.h"
#include "support/timings.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#else
#include <dlfcn.h>
#include <unistd.h>
extern char** environ;
#endif

namespace bronze::eval::cache {

namespace {

inline uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

inline uint64_t fmix64(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

inline uint64_t load64(const unsigned char* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

constexpr uint64_t kC1 = 0x87c37b91114253d5ULL;
constexpr uint64_t kC2 = 0x4cf5ad432745937fULL;

Digest murmur3(std::string_view bytes, uint64_t seed) {
    const auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
    const size_t len = bytes.size();
    const size_t nblocks = len / 16;
    uint64_t h1 = seed;
    uint64_t h2 = seed;
    for (size_t i = 0; i < nblocks; ++i) {
        uint64_t k1 = load64(data + i * 16);
        uint64_t k2 = load64(data + i * 16 + 8);
        k1 *= kC1;
        k1 = rotl64(k1, 31);
        k1 *= kC2;
        h1 ^= k1;
        h1 = rotl64(h1, 27);
        h1 += h2;
        h1 = h1 * 5 + 0x52dce729;
        k2 *= kC2;
        k2 = rotl64(k2, 33);
        k2 *= kC1;
        h2 ^= k2;
        h2 = rotl64(h2, 31);
        h2 += h1;
        h2 = h2 * 5 + 0x38495ab5;
    }
    const unsigned char* tail = data + nblocks * 16;
    const size_t rem = len & 15;
    if (rem > 8) {
        uint64_t k2 = 0;
        for (size_t i = rem; i-- > 8;) k2 = (k2 << 8) | tail[i];
        k2 *= kC2;
        k2 = rotl64(k2, 33);
        k2 *= kC1;
        h2 ^= k2;
    }
    if (rem > 0) {
        uint64_t k1 = 0;
        for (size_t i = std::min<size_t>(rem, 8); i-- > 0;) k1 = (k1 << 8) | tail[i];
        k1 *= kC1;
        k1 = rotl64(k1, 31);
        k1 *= kC2;
        h1 ^= k1;
    }
    h1 ^= len;
    h2 ^= len;
    h1 += h2;
    h2 += h1;
    h1 = fmix64(h1);
    h2 = fmix64(h2);
    h1 += h2;
    h2 += h1;
    return Digest{h1, h2};
}

std::string binaryIdentity() {
    std::filesystem::path self;
#ifdef _WIN32
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&binaryIdentity), &module)) {
        std::wstring buf(1024, L'\0');
        for (;;) {
            const DWORD n = GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
            if (n == 0) break;
            if (n < buf.size()) {
                buf.resize(n);
                self = std::filesystem::path(buf);
                break;
            }
            buf.resize(buf.size() * 2);
        }
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&binaryIdentity), &info) && info.dli_fname) self = info.dli_fname;
#endif
    if (self.empty()) return {};
    std::error_code ec;
    const auto size = std::filesystem::file_size(self, ec);
    if (ec) return {};
#ifdef _WIN32
    // An image says itself which build it is: its headers hold when it was linked,
    // the sizes of its sections and its checksum. So a copy of it elsewhere, on
    // another computer too, is the same binary, and code made for one runs on all.
    std::ifstream image(self, std::ios::binary);
    std::string head(4096, '\0');
    if (image.read(head.data(), static_cast<std::streamsize>(head.size())))
        return "image|" + std::to_string(size) + "|" + hashBytes(head).hex();
#endif
    const auto mtime = std::filesystem::last_write_time(self, ec);
    if (ec) return {};
    return self.generic_string() + "|" + std::to_string(size) + "|" +
           std::to_string(static_cast<long long>(mtime.time_since_epoch().count()));
}

constexpr uint64_t kAllocUnit = 4096;
constexpr std::string_view kWarmHeader = "bzw1";

std::filesystem::path warmFile(const std::string& dir, const Digest& key) {
    return std::filesystem::path(dir) / (key.hex() + detail::kWarmExt);
}

}  // namespace

namespace detail {

void putU32(std::string& out, uint32_t v) {
    char b[4];
    std::memcpy(b, &v, 4);
    out.append(b, 4);
}

void putU64(std::string& out, uint64_t v) {
    char b[8];
    std::memcpy(b, &v, 8);
    out.append(b, 8);
}

void putStr(std::string& out, std::string_view s) {
    putU64(out, s.size());
    out.append(s.data(), s.size());
}

bool Cursor::take(size_t n) {
    if (!ok_ || b_.size() - pos_ < n) {
        ok_ = false;
        return false;
    }
    pos_ += n;
    return true;
}

uint32_t Cursor::u32() {
    uint32_t v = 0;
    if (!take(4)) return 0;
    std::memcpy(&v, b_.data() + pos_ - 4, 4);
    return v;
}

uint64_t Cursor::u64() {
    uint64_t v = 0;
    if (!take(8)) return 0;
    std::memcpy(&v, b_.data() + pos_ - 8, 8);
    return v;
}

std::string_view Cursor::str() {
    const uint64_t n = u64();
    if (!ok_ || n > b_.size() - pos_) {
        ok_ = false;
        return {};
    }
    std::string_view s = b_.substr(pos_, static_cast<size_t>(n));
    pos_ += static_cast<size_t>(n);
    return s;
}

size_t Cursor::count(size_t minBytes) {
    const uint64_t n = u64();
    if (!ok_ || n > (b_.size() - pos_) / minBytes) {
        ok_ = false;
        return 0;
    }
    return static_cast<size_t>(n);
}

bool readWholeFile(const std::filesystem::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    out.resize(static_cast<size_t>(size));
    in.seekg(0);
    if (size > 0 && !in.read(out.data(), size)) return false;
    return true;
}

void putProvenance(std::string& payload, const SourceSet& sources, const modules::DependencyLog& deps) {
    const std::unordered_set<std::string_view> onDisk(deps.filesRead.begin(), deps.filesRead.end());
    putU64(payload, sources.size());
    for (size_t i = 0; i < sources.size(); ++i) {
        const SourceBuffer& buf = sources.at(static_cast<uint16_t>(i));
        putStr(payload, buf.name());
        if (i == 0 || onDisk.count(buf.name())) {
            const Digest d = hashBytes(buf.text());
            putU64(payload, kFileByDigest);
            putU64(payload, d.lo);
            putU64(payload, d.hi);
        } else {
            putU64(payload, kFileEmbedded);
            putStr(payload, buf.text());
        }
    }
    putU64(payload, deps.globs.size());
    for (const auto& g : deps.globs) {
        putStr(payload, g.dirSpecifier);
        putStr(payload, g.importer);
        putStr(payload, g.namePrefix);
        putStr(payload, g.tail);
        putU64(payload, g.names.size());
        for (const auto& n : g.names) putStr(payload, n);
    }
    putStr(payload, modules::packResolutions(deps));
}

bool readProvenance(Cursor& c, Provenance& out) {
    out.files.resize(c.count(24));
    for (auto& f : out.files) {
        f.name = c.str();
        const uint64_t kind = c.u64();
        if (kind == kFileEmbedded) {
            f.embedded = true;
            f.text = c.str();
        } else if (kind == kFileByDigest) {
            f.digest.lo = c.u64();
            f.digest.hi = c.u64();
        } else {
            return false;
        }
    }
    out.deps.globs.resize(c.count(40));
    for (auto& g : out.deps.globs) {
        g.dirSpecifier = c.str();
        g.importer = c.str();
        g.namePrefix = c.str();
        g.tail = c.str();
        g.names.resize(c.count(8));
        for (auto& n : g.names) n = c.str();
    }
    if (!modules::unpackResolutions(c.str(), out.deps)) return false;
    if (!c.ok() || out.files.empty() || out.files[0].embedded) return false;
    // (The entry is the host's own to have read.)
    for (size_t i = 1; i < out.files.size(); ++i) {
        if (!out.files[i].embedded) out.deps.filesRead.emplace_back(out.files[i].name);
    }
    return true;
}

bool verifyProvenance(const Provenance& p, std::string_view entryText,
                      const std::vector<modules::ModuleRoot>& moduleRoots, SourceSet* out, std::string& why) {
    if (out) out->add(std::string(p.files[0].name), std::string(entryText));
    for (size_t i = 1; i < p.files.size(); ++i) {
        if (p.files[i].embedded) {
            if (out) out->add(std::string(p.files[i].name), std::string(p.files[i].text));
            continue;
        }
        std::string text;
        if (!readWholeFile(std::filesystem::path(std::string(p.files[i].name)), text)) {
            why = "source missing: " + std::string(p.files[i].name);
            return false;
        }
        if (hashBytes(text) != p.files[i].digest) {
            why = "source changed: " + std::string(p.files[i].name);
            return false;
        }
        if (out) out->add(std::string(p.files[i].name), std::move(text));
    }
    if (!modules::dependenciesUnchanged(p.deps, moduleRoots)) {
        why = "module resolution changed";
        return false;
    }
    return true;
}

std::filesystem::path entryFile(const std::string& dir, const Digest& key) {
    return std::filesystem::path(dir) / (key.hex() + kExt);
}

std::filesystem::path nativeModuleFile(const std::string& dir, const Digest& key) {
    return std::filesystem::path(dir) / (key.hex() + kNativeModExt);
}

std::vector<std::string> bronzeEnvironment() {
    std::vector<std::string> vars;
    auto consider = [&](const char* kv) {
        if (std::strncmp(kv, "BRONZE_", 7) != 0) return;
        if (std::strncmp(kv, "BRONZE_TIMINGS=", 15) == 0) return;
        if (std::strncmp(kv, "BRONZE_CODE_CACHE_NATIVE", 24) == 0) return;
        vars.emplace_back(kv);
    };
#ifdef _WIN32
    if (char* block = GetEnvironmentStringsA()) {
        for (const char* p = block; *p; p += std::strlen(p) + 1) consider(p);
        FreeEnvironmentStringsA(block);
    }
#else
    for (char** e = environ; e && *e; ++e) consider(*e);
#endif
    std::sort(vars.begin(), vars.end());
    return vars;
}

uint64_t processId() {
#ifdef _WIN32
    return static_cast<uint64_t>(_getpid());
#else
    return static_cast<uint64_t>(getpid());
#endif
}

uint64_t diskBytes(uint64_t size) { return (size + kAllocUnit - 1) / kAllocUnit * kAllocUnit; }

bool keyOfName(const std::string& name, const char* ext, KeyName& key) {
    const size_t extLen = std::strlen(ext);
    if (name.size() != key.size() + extLen) return false;
    if (name.compare(key.size(), extLen, ext) != 0) return false;
    for (size_t i = 0; i < key.size(); ++i) {
        const char c = name[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        key[i] = c;
    }
    return true;
}

std::filesystem::path cacheFile(const std::string& dir, const KeyName& key, const char* ext) {
    return std::filesystem::path(dir) / (std::string(key.data(), key.size()) + ext);
}

}  // namespace detail

std::string Digest::hex() const {
    static const char* kDigits = "0123456789abcdef";
    std::string s(32, '0');
    for (int i = 0; i < 16; ++i) {
        s[15 - i] = kDigits[(hi >> (i * 4)) & 15];
        s[31 - i] = kDigits[(lo >> (i * 4)) & 15];
    }
    return s;
}

Digest hashBytes(std::string_view bytes) { return murmur3(bytes, 0x62726f6e7a65ULL); }

void KeyBuilder::field(std::string_view s) {
    material_ += std::to_string(s.size());
    material_ += ':';
    material_.append(s.data(), s.size());
}

void KeyBuilder::part(std::string_view name) { partStarts_.emplace_back(std::string(name), material_.size()); }

std::vector<KeyPart> KeyBuilder::parts() const {
    std::vector<KeyPart> out;
    for (size_t i = 0; i < partStarts_.size(); ++i) {
        const size_t begin = partStarts_[i].second;
        const size_t end = i + 1 < partStarts_.size() ? partStarts_[i + 1].second : material_.size();
        out.push_back({partStarts_[i].first, hashBytes(std::string_view(material_).substr(begin, end - begin))});
    }
    return out;
}

const std::string& processKeyMaterial() {
    static const std::string material = [] {
        const std::string identity = binaryIdentity();
        if (identity.empty()) return std::string();
        const brass::Target host = brass::Target::host();
        std::string m = "v" + std::to_string(detail::kVersion) + "|abi" + std::to_string(BRONZE_ABI_FINGERPRINT) +
                        "|cg" + std::string(brass::codegen_fingerprint()) + "|sh" +
                        std::to_string(selfhost::libraryDigest()) + "|arch" +
                        std::to_string(static_cast<int>(host.arch())) + "|os" +
                        std::to_string(static_cast<int>(host.os())) + "|avx" +
                        (brass::Target::host_has_avx() ? "1" : "0") + "|avx2" +
                        (brass::host_has_avx2() ? "1" : "0") + "|" + identity;
        for (const auto& v : detail::bronzeEnvironment()) m += "|" + v;
        return m;
    }();
    return material;
}

bool load(const std::string& dir, const Digest& key, std::string_view entryText,
          const std::vector<modules::ModuleRoot>& moduleRoots, bool retainSource, Hit& out, std::string& why,
          bool allowNative, const modules::ModuleAccessCheck& accessCheck) {
    support::PhaseTimer timer(support::timingsEnabled(), 4);
    const std::filesystem::path path = detail::entryFile(dir, key);
    std::string bytes;
    if (!detail::readWholeFile(path, bytes)) {
        why = "no entry";
        return false;
    }
    timer.mark("read entry");
    detail::Cursor h(bytes);
    const uint32_t magic = h.u32();
    const uint32_t version = h.u32();
    const uint32_t abi = h.u32();
    (void)h.u32();
    const uint64_t keyLo = h.u64();
    const uint64_t keyHi = h.u64();
    const uint64_t payloadLen = h.u64();
    const uint64_t checksum = h.u64();
    if (!h.ok() || magic != detail::kMagic) {
        why = "not a cache entry";
        return false;
    }
    if (version != detail::kVersion || abi != BRONZE_ABI_FINGERPRINT) {
        why = "format or ABI changed";
        return false;
    }
    if (keyLo != key.lo || keyHi != key.hi) {
        why = "key mismatch";
        return false;
    }
    if (payloadLen != bytes.size() - detail::kHeaderSize) {
        why = "truncated";
        return false;
    }
    const std::string_view payload = std::string_view(bytes).substr(detail::kHeaderSize);
    if (hashBytes(payload).lo != checksum) {
        why = "checksum mismatch";
        return false;
    }
    timer.mark("checksum");

    detail::Cursor c(payload);
    const std::string resName(c.str());
    detail::Provenance prov;
    const bool provOk = detail::readProvenance(c, prov);
    const std::string_view ilBytes = c.str();
    if (!provOk || !c.ok() || !c.atEnd()) {
        why = "malformed entry";
        return false;
    }
    const std::vector<detail::FileRef>& files = prov.files;
    if (hashBytes(entryText) != files[0].digest) {
        why = "entry changed";
        return false;
    }
    // Every file the program was built from is asked about before any is read
    // (verifyProvenance reads them all): a grant taken back since the entry was
    // stored is a miss, not a program run from code the host now refuses.
    if (accessCheck) {
        for (const auto* list : {&prov.deps.filesRead, &prov.deps.typeFilesRead}) {
            for (const std::string& read : *list) {
                if (!accessCheck(std::filesystem::path(read)).empty()) {
                    why = "a module it reads is refused";
                    return false;
                }
            }
        }
    }

    // Fast path: if a cached native shared image (`<key>.mod.<ext>`) exists beside
    // `<key>.bzc`, verify provenance first and map the native image directly,
    // skipping IL deserialization, proof checks, MIR lowering, and JIT tiering.
    if (allowNative && nativeCodeCacheEnabled()) {
        std::error_code modEc;
        if (std::filesystem::is_regular_file(detail::nativeModuleFile(dir, key), modEc)) {
            if (!detail::verifyProvenance(prov, entryText, moduleRoots, nullptr, why)) return false;
            auto loaded = std::make_shared<LoadedModule>();
            if (tryLoadNativeModule(dir, key, checksum, resName, *loaded)) {
                out.resName = resName;
                out.hasNativeModule = true;
                out.nativeModule = std::move(loaded);
                std::error_code ec;
                std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
                timer.mark("native hit");
                return true;
            }
        }
    }

    auto module = std::make_unique<il::Module>();
    std::string err;
    bool decoded = false;
    std::thread decoder([&] { decoded = il::deserializeModule(ilBytes, *module, err); });
    struct Join {
        std::thread& t;
        ~Join() { if (t.joinable()) t.join(); }
    } join{decoder};
    if (!detail::verifyProvenance(prov, entryText, moduleRoots, &out.sources, why)) return false;
    timer.mark("sources+resolution");

    decoder.join();
    if (!decoded) {
        why = err;
        return false;
    }
    timer.mark("decode wait");

    const lower::SelfHostLibrary* lib = selfhost::library();
    const bool withLibrary = lib && module->sourceFiles.size() == files.size() + 1 &&
                             module->sourceFiles.back() == lib->sourceName;
    if (module->sourceFiles.size() != files.size() && !withLibrary) {
        why = "malformed entry";
        return false;
    }
    std::vector<std::string_view> texts;
    texts.reserve(out.sources.size() + 1);
    for (size_t i = 0; i < out.sources.size(); ++i) texts.push_back(out.sources.at(static_cast<uint16_t>(i)).text());
    if (withLibrary) texts.push_back(lib->sourceText);
    il::attachSources(*module, texts, retainSource);
    out.module = std::move(module);
    out.resName = resName;
    timer.mark("attach");

    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
    return true;
}

bool detail::inspectEntry(const std::string& dir, const Digest& key, std::string_view entryText,
                          const std::vector<modules::ModuleRoot>& moduleRoots,
                          const modules::ModuleAccessCheck& accessCheck, uint64_t& outChecksum,
                          std::vector<std::string>& outFilesRead, bool& outHasValidNative, std::string& why) {
    outChecksum = 0;
    outFilesRead.clear();
    outHasValidNative = false;
    const std::filesystem::path path = detail::entryFile(dir, key);
    std::string bytes;
    if (!detail::readWholeFile(path, bytes)) {
        why = "no entry";
        return false;
    }
    detail::Cursor h(bytes);
    const uint32_t magic = h.u32();
    const uint32_t version = h.u32();
    const uint32_t abi = h.u32();
    (void)h.u32();
    const uint64_t keyLo = h.u64();
    const uint64_t keyHi = h.u64();
    const uint64_t payloadLen = h.u64();
    const uint64_t checksum = h.u64();
    if (!h.ok() || magic != detail::kMagic || version != detail::kVersion || abi != BRONZE_ABI_FINGERPRINT ||
        keyLo != key.lo || keyHi != key.hi || payloadLen != bytes.size() - detail::kHeaderSize) {
        why = "invalid or stale header";
        return false;
    }
    const std::string_view payload = std::string_view(bytes).substr(detail::kHeaderSize);
    if (hashBytes(payload).lo != checksum) {
        why = "checksum mismatch";
        return false;
    }
    detail::Cursor c(payload);
    (void)c.str();  // resName
    detail::Provenance prov;
    const bool provOk = detail::readProvenance(c, prov);
    (void)c.str();  // ilBytes
    if (!provOk || !c.ok() || !c.atEnd() || prov.files.empty()) {
        why = "malformed entry";
        return false;
    }
    if (hashBytes(entryText) != prov.files[0].digest) {
        why = "entry changed";
        return false;
    }
    if (accessCheck) {
        for (const auto* list : {&prov.deps.filesRead, &prov.deps.typeFilesRead}) {
            for (const std::string& read : *list) {
                if (!accessCheck(std::filesystem::path(read)).empty()) {
                    why = "a module it reads is refused";
                    return false;
                }
            }
        }
    }
    if (!detail::verifyProvenance(prov, entryText, moduleRoots, nullptr, why)) return false;
    outChecksum = checksum;
    outFilesRead = prov.deps.filesRead;

#if defined(BRONZE_EMBED_SHARED_BUILD)
    if (nativeCodeCacheEnabled()) {
        const std::filesystem::path modPath = detail::nativeModuleFile(dir, key);
        std::error_code ec;
        if (std::filesystem::is_regular_file(modPath, ec)) {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string entrySym = "bronze_u_";
            for (int i = 15; i >= 0; --i) entrySym.push_back(kHex[(checksum >> (i * 4)) & 0xFu]);
            std::string err;
            if (void* image = bronze::eval::detail::openModuleImage(modPath, err)) {
                const auto* stamp = static_cast<const uint32_t*>(
                    bronze::eval::detail::moduleImageSymbol(image, entrySym + "_abi_fingerprint"));
                void* entry = bronze::eval::detail::moduleImageSymbol(image, entrySym);
                outHasValidNative = stamp && *stamp == BRONZE_ABI_FINGERPRINT && entry != nullptr;
                bronze::eval::detail::closeModuleImage(image);
            }
        }
    }
#endif
    return true;
}

void store(const std::string& dir, uint64_t maxBytes, const Digest& key, const std::string& resName,
           const SourceSet& sources, const modules::DependencyLog& deps, const il::Module& module) {
    if (sources.empty()) return;
    std::string payload;
    detail::putStr(payload, resName);
    detail::putProvenance(payload, sources, deps);
    detail::putStr(payload, il::serializeModule(module));

    std::string header;
    detail::putU32(header, detail::kMagic);
    detail::putU32(header, detail::kVersion);
    detail::putU32(header, BRONZE_ABI_FINGERPRINT);
    detail::putU32(header, 0);
    detail::putU64(header, key.lo);
    detail::putU64(header, key.hi);
    detail::putU64(header, payload.size());
    detail::putU64(header, hashBytes(payload).lo);

    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    static std::atomic<uint64_t> counter{0};
    const std::filesystem::path finalPath = detail::entryFile(dir, key);
    const std::filesystem::path tmp =
        std::filesystem::path(dir) / (key.hex() + ".tmp" + std::to_string(detail::processId()) + "_" +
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
    detail::protectKey(dir, key.hex());
    std::filesystem::rename(tmp, finalPath, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return;
    }
    invalidateNativeModule(dir, key);
    detail::requestTrim(dir, maxBytes, key.hex(), detail::diskBytes(header.size() + payload.size()));
}

std::vector<std::string> loadWarmList(const std::string& dir, const Digest& key) {
    std::vector<std::string> names;
    std::ifstream in(warmFile(dir, key), std::ios::binary);
    if (!in) return names;
    std::string line;
    if (!std::getline(in, line) || line != kWarmHeader) return names;
    while (std::getline(in, line)) {
        if (!line.empty()) names.push_back(std::move(line));
    }
    return names;
}

void storeWarmList(const std::string& dir, const Digest& key, const std::vector<std::string>& names) {
    if (names.empty() || !std::filesystem::exists(detail::entryFile(dir, key))) return;
    std::string text(kWarmHeader);
    text += '\n';
    for (const std::string& n : names) {
        if (n.find('\n') != std::string::npos) continue;
        text += n;
        text += '\n';
    }
    static std::atomic<uint64_t> counter{0};
    const std::filesystem::path tmp =
        std::filesystem::path(dir) / (key.hex() + ".tmpw" + std::to_string(detail::processId()) + "_" +
                                      std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));
    std::error_code ec;
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return;
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        if (!out) {
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::filesystem::rename(tmp, warmFile(dir, key), ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

}  // namespace bronze::eval::cache
