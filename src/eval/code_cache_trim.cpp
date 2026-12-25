// Background LRU trimmer (accounting for .bzc, .bzw, and native .mod.<ext>
// images, with Windows locked-DLL skip-eviction) and ahead-of-time ModuleRecord
// persistence extracted from code_cache.cpp.

#include "eval/code_cache_internal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>

#include "abi/bronze_abi.h"
#include "selfhost/selfhost_library.h"

namespace bronze::eval::cache {

namespace {

using namespace bronze::eval::cache::detail;

uint64_t lowWater(uint64_t maxBytes) { return maxBytes - maxBytes / 8; }

// Walks `dir` and, when everything the cache keeps there (.bzc entries, .bzw
// warm lists, native .mod.<ext> images, and active writes) exceeds `maxBytes`,
// deletes least-recently-used entries down to `lowWater(maxBytes)`.
// On Windows, a mapped `.mod.dll` cannot be deleted while in use; when removing
// the native image fails, its entry is skipped and remains counted in `total`.
uint64_t trimDir(const std::string& dir, uint64_t maxBytes, const std::function<bool(const std::string&)>& kept) {
    struct Item {
        KeyName key;                  // <key>.bzc
        uint64_t bytes = 0;           // .bzc + .bzw + .bzo + .mod.<ext>
        bool hasNative = false;
        std::filesystem::file_time_type mtime;
    };
    struct Sidecar {
        KeyName key;
        uint64_t bytes = 0;
        const char* ext = nullptr;
    };
    std::vector<Item> items;
    std::vector<Sidecar> sidecars;
    uint64_t total = 0;
    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        std::error_code e2;
        if (!entry.is_regular_file(e2)) continue;
        const auto mtime = entry.last_write_time(e2);
        if (e2) continue;
        const uint64_t size = entry.file_size(e2);
        if (e2) continue;
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp") != std::string::npos) {
            if (now - mtime > std::chrono::minutes(10)) {
                std::filesystem::remove(entry.path(), e2);
                if (e2) total += diskBytes(size);
            } else {
                total += diskBytes(size);
            }
            continue;
        }
        KeyName key;
        if (keyOfName(name, kWarmExt, key)) {
            sidecars.push_back({key, diskBytes(size), kWarmExt});
        } else if (keyOfName(name, kOptimizedExt, key)) {
            sidecars.push_back({key, diskBytes(size), kOptimizedExt});
        } else if (keyOfName(name, kNativeModExt, key)) {
            sidecars.push_back({key, diskBytes(size), kNativeModExt});
        } else if (keyOfName(name, kExt, key)) {
            items.push_back({key, diskBytes(size), false, mtime});
        }
    }

    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.key < b.key; });
    for (const Sidecar& sc : sidecars) {
        auto it = std::lower_bound(items.begin(), items.end(), sc.key,
                                   [](const Item& a, const KeyName& b) { return a.key < b; });
        if (it != items.end() && it->key == sc.key) {
            it->bytes += sc.bytes;
            if (sc.ext == kNativeModExt) it->hasNative = true;
        } else {
            std::error_code e2;
            std::filesystem::remove(cacheFile(dir, sc.key, sc.ext), e2);
            if (e2) total += sc.bytes;
        }
    }

    for (const Item& item : items) total += item.bytes;
    if (total <= maxBytes) return total;

    const uint64_t target = lowWater(maxBytes);
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.mtime < b.mtime; });
    for (const auto& item : items) {
        if (total <= target) break;
        if (kept(std::string(item.key.data(), item.key.size()))) continue;
        std::error_code e2;
        if (item.hasNative) {
            const auto modPath = cacheFile(dir, item.key, kNativeModExt);
            std::filesystem::remove(modPath, e2);
            // If the native module is still mapped (Windows LoadLibrary lock),
            // keep the whole entry intact and move on to the next-oldest item.
            if (e2) continue;
        }
        if (!std::filesystem::remove(cacheFile(dir, item.key, kExt), e2)) continue;
        std::filesystem::remove(cacheFile(dir, item.key, kWarmExt), e2);
        std::filesystem::remove(cacheFile(dir, item.key, kOptimizedExt), e2);
        total -= item.bytes;
    }
    return total;
}

struct TrimState {
    uint64_t estimate = 0;
    uint64_t maxBytes = 0;
    std::string keep;
    bool walked = false;
    bool pending = false;
};

struct Trimmer {
    std::mutex mutex;
    std::condition_variable cv;
    std::map<std::string, TrimState> dirs;
    bool started = false;
    bool busy = false;

    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            cv.wait(lock, [&] {
                for (auto& [d, s] : dirs) {
                    if (s.pending) return true;
                }
                return false;
            });
            for (auto& [dir, s] : dirs) {
                if (!s.pending) continue;
                s.pending = false;
                const std::string d = dir;
                const uint64_t maxBytes = s.maxBytes;
                busy = true;
                lock.unlock();
                const uint64_t total = trimDir(d, maxBytes, [&](const std::string& hex) {
                    std::lock_guard<std::mutex> guard(mutex);
                    const std::string& keep = dirs[d].keep;
                    return !keep.empty() && keep == hex;
                });
                lock.lock();
                busy = false;
                TrimState& after = dirs[d];
                after.estimate = total;
                after.walked = true;
                cv.notify_all();
                break;
            }
        }
    }
};

Trimmer& trimmer() {
    static auto* t = new Trimmer();
    return *t;
}

constexpr uint32_t kRecordMagic = 0x325A4D42u;  // "BMZ2"

std::string differingParts(const std::vector<KeyPart>& recorded, const std::vector<KeyPart>& now) {
    std::string out;
    const bool sameInputs =
        recorded.size() == now.size() &&
        std::equal(recorded.begin(), recorded.end(), now.begin(),
                   [](const KeyPart& a, const KeyPart& b) { return a.name == b.name; });
    for (size_t i = 0; i < now.size(); ++i) {
        if (sameInputs && recorded[i].digest == now[i].digest) continue;
        if (!out.empty()) out += ", ";
        out += now[i].name;
    }
    return out;
}

}  // namespace

namespace detail {

void protectKey(const std::string& dir, const std::string& keep) {
    Trimmer& t = trimmer();
    std::lock_guard<std::mutex> lock(t.mutex);
    t.dirs[dir].keep = keep;
}

void requestTrim(const std::string& dir, uint64_t maxBytes, const std::string& keep, uint64_t storedBytes) {
    Trimmer& t = trimmer();
    std::lock_guard<std::mutex> lock(t.mutex);
    TrimState& s = t.dirs[dir];
    s.estimate += storedBytes;
    s.maxBytes = maxBytes;
    s.keep = keep;
    if (s.walked && s.estimate <= maxBytes) return;
    s.pending = true;
    if (!t.started) {
        t.started = true;
        std::thread([&t] { t.run(); }).detach();
    }
    t.cv.notify_all();
}

}  // namespace detail

void waitForTrims() {
    Trimmer& t = trimmer();
    std::unique_lock<std::mutex> lock(t.mutex);
    t.cv.wait(lock, [&] {
        if (t.busy) return false;
        for (auto& [d, s] : t.dirs) {
            if (s.pending) return false;
        }
        return true;
    });
}

const std::string& moduleKeyMaterial() {
    static const std::string material = [] {
        std::string m = "module-v" + std::to_string(kVersion) + "|abi" + std::to_string(BRONZE_ABI_FINGERPRINT);
        m += "|selfhost" + std::to_string(selfhost::libraryDigest());
        for (const auto& v : bronzeEnvironment()) m += "|" + v;
        return m;
    }();
    return material;
}

bool writeModuleRecord(const std::filesystem::path& path, const Digest& key, const std::vector<KeyPart>& parts,
                       const ModuleRecord& record, const SourceSet& sources, const modules::DependencyLog& deps,
                       std::string& err) {
    if (sources.empty()) {
        err = "the program has no sources";
        return false;
    }
    std::string payload;
    putU32(payload, static_cast<uint32_t>(parts.size()));
    for (const KeyPart& p : parts) {
        putStr(payload, p.name);
        putU64(payload, p.digest.lo);
        putU64(payload, p.digest.hi);
    }
    putStr(payload, record.resName);
    putStr(payload, record.entrySymbol);
    putStr(payload, record.moduleFile);
    putProvenance(payload, sources, deps);

    std::string header;
    putU32(header, kRecordMagic);
    putU32(header, kVersion);
    putU32(header, BRONZE_ABI_FINGERPRINT);
    putU32(header, 0);
    putU64(header, key.lo);
    putU64(header, key.hi);
    putU64(header, payload.size());
    putU64(header, hashBytes(payload).lo);

    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path tmp = path;
    tmp += ".tmp" + std::to_string(processId());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = "cannot write " + tmp.string();
            return false;
        }
        out.write(header.data(), static_cast<std::streamsize>(header.size()));
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.close();
        if (!out) {
            std::filesystem::remove(tmp, ec);
            err = "cannot write " + tmp.string();
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::error_code rm;
        std::filesystem::remove(tmp, rm);
        err = "cannot replace " + path.string() + ": " + ec.message();
        return false;
    }
    return true;
}

bool readModuleRecord(const std::filesystem::path& path, const Digest& key, const std::vector<KeyPart>& parts,
                      std::string_view entryText, const std::vector<modules::ModuleRoot>& moduleRoots,
                      ModuleRecord& out, std::string& why) {
    std::string bytes;
    if (!readWholeFile(path, bytes)) {
        why = "no module record";
        return false;
    }
    Cursor h(bytes);
    const uint32_t magic = h.u32();
    const uint32_t version = h.u32();
    const uint32_t abi = h.u32();
    (void)h.u32();
    const uint64_t keyLo = h.u64();
    const uint64_t keyHi = h.u64();
    const uint64_t payloadLen = h.u64();
    const uint64_t checksum = h.u64();
    if (!h.ok() || magic != kRecordMagic) {
        why = "not a module record";
        return false;
    }
    if (version != kVersion || abi != BRONZE_ABI_FINGERPRINT) {
        why = "built against another bronze ABI";
        return false;
    }
    if (payloadLen != bytes.size() - kHeaderSize) {
        why = "truncated record";
        return false;
    }
    const std::string_view payload = std::string_view(bytes).substr(kHeaderSize);
    if (hashBytes(payload).lo != checksum) {
        why = "damaged record";
        return false;
    }
    Cursor c(payload);
    std::vector<KeyPart> recorded(c.u32());
    for (KeyPart& p : recorded) {
        if (!c.ok()) break;
        p.name = std::string(c.str());
        p.digest.lo = c.u64();
        p.digest.hi = c.u64();
    }
    if (keyLo != key.lo || keyHi != key.hi) {
        const std::string differ = c.ok() ? differingParts(recorded, parts) : std::string();
        why = "compiled with other inputs (" + (differ.empty() ? std::string("unnamed") : differ) + ")";
        return false;
    }
    out.resName = std::string(c.str());
    out.entrySymbol = std::string(c.str());
    out.moduleFile = std::string(c.str());
    Provenance prov;
    if (!readProvenance(c, prov) || !c.ok() || !c.atEnd() || out.entrySymbol.empty() || out.moduleFile.empty()) {
        why = "malformed record";
        return false;
    }
    if (hashBytes(entryText) != prov.files[0].digest) {
        why = "entry changed";
        return false;
    }
    return verifyProvenance(prov, entryText, moduleRoots, nullptr, why);
}

}  // namespace bronze::eval::cache
