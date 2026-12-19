#include "cli/driver_build_cache.h"

#include <brass/cache/artifact_cache.hpp>
#include <brass/core/hash128.hpp>

#include "abi/bronze_abi.h"
#include "il/serialize.h"
#include "lower/lower.h"
#include "selfhost/selfhost_library.h"
#include "types/infer.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_set>

#ifndef _WIN32
extern char** environ;
#endif

namespace bronze::cli {

namespace {

constexpr uint64_t kMaxBuildIlCacheBytes = 512ULL * 1024 * 1024;  // 512 MiB
constexpr uint32_t kProvMagic = 0x31565042u;                      // "BPV1"

bool envTrue(const char* name) {
    const char* v = std::getenv(name);
    return v && (std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0 || std::strcmp(v, "TRUE") == 0);
}

bool envFalse(const char* name) {
    const char* v = std::getenv(name);
    return v && (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0 || std::strcmp(v, "FALSE") == 0);
}

bool readFileBytes(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    if (!f && !f.eof()) return false;
    out = ss.str();
    return true;
}

brass::Digest128 digestOf(std::string_view s) {
    brass::Hasher128 h(0x62726f6e7a65696cULL);
    h.update(s.data(), s.size());
    return h.finish();
}

brass::cache::ArtifactCache* sharedBuildIlCache() {
    if (envTrue("BRONZE_NO_CACHE") || envFalse("BRO_CODE_CACHE")) return nullptr;
    const std::filesystem::path dir =
        brass::cache::default_cache_dir("bronze", "build-il-cache", "BRO_CODE_CACHE_DIR");
    if (dir.empty()) return nullptr;
    // Never destroyed: a build on another thread may still be using it as the
    // process exits (as sharedBronzeFunctionCache).
    struct Shared {
        std::mutex mu;
        std::filesystem::path dir;
        brass::cache::ArtifactCache* cache = nullptr;
    };
    static auto* shared = new Shared;
    std::lock_guard<std::mutex> lock(shared->mu);
    if (!shared->cache || shared->dir != dir) {
        shared->dir = dir;
        shared->cache = new brass::cache::ArtifactCache(dir, kMaxBuildIlCacheBytes,
                                                        /*shard_subdirs=*/false);
    }
    return shared->cache;
}

std::vector<std::string> sortedBronzeEnv() {
    std::vector<std::string> vars;
#ifndef _WIN32
    if (environ) {
        for (char** p = environ; *p; ++p) {
            std::string_view entry(*p);
            if (!entry.starts_with("BRONZE_")) continue;
            if (entry.starts_with("BRONZE_TIMINGS=") || entry.starts_with("BRONZE_FN_CACHE_DIR=") ||
                entry.starts_with("BRONZE_FN_CACHE=") || entry.starts_with("BRONZE_NO_CACHE=")) {
                continue;
            }
            vars.emplace_back(entry);
        }
    }
#endif
    std::sort(vars.begin(), vars.end());
    return vars;
}

brass::cache::CacheKey computeKey(const AotIlCacheInputs& in, std::string_view entryBytes) {
    brass::cache::KeyBuilder kb("bronze.cli.aot.il/1");
    kb.add_brass_build();
    kb.add_u64("abi", BRONZE_ABI_FINGERPRINT);
    kb.add_u64("il_ver", il::kFormatVersion);
    kb.add_u64("selfhost", selfhost::libraryDigest());
    for (const std::string& env : sortedBronzeEnv()) kb.add("env", env);
    std::error_code ec;
    const auto absSrc = std::filesystem::weakly_canonical(in.sourcePath, ec);
    kb.add("src_path", ec ? in.sourcePath : absSrc.generic_string());
    kb.add_digest("entry", digestOf(entryBytes));
    kb.add("entry_as", in.moduleOptions.entryResolvesAs.generic_string());
    kb.add_bool("pub", in.moduleOptions.publishModules);
    kb.add("import_map_path", in.moduleOptions.importMapPath);
    if (!in.moduleOptions.importMapPath.empty()) {
        std::string mapBytes;
        if (!readFileBytes(in.moduleOptions.importMapPath, mapBytes)) return brass::cache::CacheKey{};
        kb.add_digest("import_map", digestOf(mapBytes));
    }
    kb.add_u64("roots_n", in.moduleOptions.moduleRoots.size());
    for (const auto& r : in.moduleOptions.moduleRoots) {
        kb.add("rp", r.prefix);
        kb.add("rt", r.target.generic_string());
    }
    kb.add_u64("globals_n", in.hostGlobals.size());
    for (const auto& g : in.hostGlobals) kb.add("g", g);
    kb.add("nm_path", in.nativeManifestPath);
    if (!in.nativeManifestPath.empty()) {
        std::string nmBytes;
        if (!readFileBytes(in.nativeManifestPath, nmBytes)) return brass::cache::CacheKey{};
        kb.add_digest("nm", digestOf(nmBytes));
    }
    kb.add("nlib", in.nativeLibPath);
    return kb.finish();
}

struct BinW {
    std::vector<uint8_t> buf;
    void u8(uint8_t v) { buf.push_back(v); }
    void u32(uint32_t v) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>(v >> (i * 8)));
    }
    void u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>(v >> (i * 8)));
    }
    void str(std::string_view s) {
        u32(static_cast<uint32_t>(s.size()));
        const auto* p = reinterpret_cast<const uint8_t*>(s.data());
        buf.insert(buf.end(), p, p + s.size());
    }
};

struct BinR {
    const uint8_t* p = nullptr;
    const uint8_t* end = nullptr;
    bool ok = true;
    explicit BinR(std::span<const uint8_t> d) : p(d.data()), end(d.data() + d.size()) {}
    bool take(size_t n) {
        if (!ok || static_cast<size_t>(end - p) < n) {
            ok = false;
            return false;
        }
        return true;
    }
    uint8_t u8() { return take(1) ? *p++ : 0; }
    uint32_t u32() {
        if (!take(4)) return 0;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p[i]) << (i * 8);
        p += 4;
        return v;
    }
    uint64_t u64() {
        if (!take(8)) return 0;
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (i * 8);
        p += 8;
        return v;
    }
    std::string str() {
        const uint32_t n = u32();
        if (!take(n)) return {};
        std::string s(reinterpret_cast<const char*>(p), n);
        p += n;
        return s;
    }
    bool atEnd() const { return ok && p == end; }
};

std::vector<uint8_t> encodeProvenance(const SourceSet& sources, const modules::DependencyLog& deps) {
    std::unordered_set<std::string_view> diskFiles(deps.filesRead.begin(), deps.filesRead.end());
    BinW w;
    w.u32(kProvMagic);
    w.u32(static_cast<uint32_t>(sources.size()));
    for (size_t i = 0; i < sources.size(); ++i) {
        const SourceBuffer& sb = sources.at(static_cast<uint16_t>(i));
        w.str(sb.name());
        const bool onDisk = (i == 0) || diskFiles.count(sb.name()) != 0;
        w.u8(onDisk ? 1u : 0u);
        if (onDisk) {
            const brass::Digest128 d = digestOf(sb.text());
            w.u64(d.lo);
            w.u64(d.hi);
        } else {
            w.str(sb.text());
        }
    }
    w.u32(static_cast<uint32_t>(deps.globs.size()));
    for (const auto& g : deps.globs) {
        w.str(g.dirSpecifier); w.str(g.importer); w.str(g.namePrefix); w.str(g.tail);
        w.u32(static_cast<uint32_t>(g.names.size()));
        for (const auto& n : g.names) w.str(n);
    }
    w.u32(static_cast<uint32_t>(deps.edges.size()));
    for (const auto& e : deps.edges) {
        w.str(e.specifier); w.str(e.importer); w.str(e.target);
    }
    w.u32(static_cast<uint32_t>(deps.extraExtensions.size()));
    for (const auto& ext : deps.extraExtensions) w.str(ext);
    w.u8(deps.usedCustomLoader ? 1u : 0u);
    return w.buf;
}

bool decodeAndVerifyProvenance(std::span<const uint8_t> bytes, std::string_view entryBytes,
                               const std::vector<modules::ModuleRoot>& roots, SourceSet& sourcesOut) {
    BinR r(bytes);
    if (r.u32() != kProvMagic) return false;
    const uint32_t fileCount = r.u32();
    if (!r.ok || fileCount == 0) return false;

    struct RecFile {
        std::string name;
        bool onDisk = false;
        brass::Digest128 digest;
        std::string embedded;
    };
    std::vector<RecFile> files(fileCount);
    for (uint32_t i = 0; i < fileCount; ++i) {
        files[i].name = r.str();
        files[i].onDisk = r.u8() != 0;
        if (files[i].onDisk) {
            files[i].digest.lo = r.u64();
            files[i].digest.hi = r.u64();
        } else {
            files[i].embedded = r.str();
        }
    }
    modules::DependencyLog deps;
    const uint32_t globN = r.u32();
    if (!r.ok) return false;
    deps.globs.resize(globN);
    for (uint32_t i = 0; i < globN; ++i) {
        deps.globs[i].dirSpecifier = r.str();
        deps.globs[i].importer = r.str();
        deps.globs[i].namePrefix = r.str();
        deps.globs[i].tail = r.str();
        const uint32_t nn = r.u32();
        if (!r.ok) return false;
        deps.globs[i].names.resize(nn);
        for (uint32_t j = 0; j < nn; ++j) deps.globs[i].names[j] = r.str();
    }
    const uint32_t edgeN = r.u32();
    if (!r.ok) return false;
    deps.edges.resize(edgeN);
    for (uint32_t i = 0; i < edgeN; ++i) {
        deps.edges[i].specifier = r.str();
        deps.edges[i].importer = r.str();
        deps.edges[i].target = r.str();
    }
    const uint32_t extN = r.u32();
    if (!r.ok) return false;
    deps.extraExtensions.resize(extN);
    for (uint32_t i = 0; i < extN; ++i) deps.extraExtensions[i] = r.str();
    deps.usedCustomLoader = r.u8() != 0;
    if (!r.atEnd() || deps.usedCustomLoader) return false;

    if (!modules::dependenciesUnchanged(deps, roots)) return false;

    for (uint32_t i = 0; i < fileCount; ++i) {
        if (!files[i].onDisk) {
            sourcesOut.add(files[i].name, std::move(files[i].embedded));
            continue;
        }
        std::string text;
        if (i == 0) {
            text.assign(entryBytes.data(), entryBytes.size());
        } else if (!readFileBytes(files[i].name, text)) {
            return false;
        }
        if (digestOf(text) != files[i].digest) return false;
        sourcesOut.add(files[i].name, std::move(text));
    }
    return true;
}

std::optional<il::Module> tryLoadCachedAotIl(const AotIlCacheInputs& in, SourceSet& sourcesOut) {
    brass::cache::ArtifactCache* cache = sharedBuildIlCache();
    if (!cache) return std::nullopt;
    std::string entryBytes;
    if (!readFileBytes(in.sourcePath, entryBytes)) return std::nullopt;
    const brass::cache::CacheKey key = computeKey(in, entryBytes);
    if (!key.valid) return std::nullopt;

    auto art = cache->get(key);
    if (!art) return std::nullopt;
    const auto ilSpan = art->bytes("il");
    const auto provSpan = art->bytes("prov");
    if (ilSpan.empty() || provSpan.empty()) return std::nullopt;

    SourceSet verifiedSources;
    if (!decodeAndVerifyProvenance(provSpan, entryBytes, in.moduleOptions.moduleRoots, verifiedSources)) {
        return std::nullopt;
    }

    il::Module mod;
    std::string err;
    std::string_view ilView(reinterpret_cast<const char*>(ilSpan.data()), ilSpan.size());
    if (!il::deserializeModule(ilView, mod, err)) return std::nullopt;

    const lower::SelfHostLibrary* lib = selfhost::library();
    const bool withLibrary = lib && mod.sourceFiles.size() == verifiedSources.size() + 1 &&
                             mod.sourceFiles.back() == lib->sourceName;
    if (mod.sourceFiles.size() != verifiedSources.size() && !withLibrary) return std::nullopt;

    std::vector<std::string_view> texts;
    texts.reserve(verifiedSources.size() + 1);
    for (size_t i = 0; i < verifiedSources.size(); ++i) {
        texts.push_back(verifiedSources.at(static_cast<uint16_t>(i)).text());
    }
    if (withLibrary) texts.push_back(lib->sourceText);
    // Keep retainSource=true so icLayoutDigest hashes sourceTexts identically
    // before runOptimizer; driver.cpp clears sourceTexts afterwards if needed.
    il::attachSources(mod, texts, /*retainSource=*/true);

    sourcesOut = std::move(verifiedSources);
    return mod;
}

void storeCachedAotIl(const AotIlCacheInputs& in, const SourceSet& sources,
                      const modules::DependencyLog& deps, const il::Module& module) {
    if (sources.empty() || deps.usedCustomLoader) return;
    brass::cache::ArtifactCache* cache = sharedBuildIlCache();
    if (!cache) return;
    const brass::cache::CacheKey key = computeKey(in, sources.at(0).text());
    if (!key.valid) return;
    const std::string ilBytes = il::serializeModule(module);
    const std::vector<uint8_t> provBytes = encodeProvenance(sources, deps);
    cache->put(key, {brass::cache::BlobRef("il", ilBytes), brass::cache::BlobRef("prov", provBytes)});
}

}  // namespace

std::optional<il::Module> loadOrLowerAotIl(const AotIlCacheInputs& in,
                                           const lower::NativeManifest* nativeManifest,
                                           SourceSet& sources, DiagnosticSink& diags,
                                           support::PhaseTimer& timer) {
    if (auto cached = tryLoadCachedAotIl(in, sources)) {
        timer.mark("il cache");
        return cached;
    }
    modules::ModuleOptions modOpts = in.moduleOptions;
    modules::DependencyLog depLog;
    modOpts.dependencyLog = &depLog;
    auto astModule = modules::loadProgram(in.sourcePath, sources, diags, modOpts);
    timer.mark("load");
    if (!astModule) return std::nullopt;
    types::InferenceResult inferred =
        types::inferForLowering(*astModule, in.hostGlobals.empty() ? nullptr : &in.hostGlobals);
    timer.mark("infer");
    lower::AheadOfTimeOptions aot;
    aot.hostGlobals = &in.hostGlobals;
    aot.nativeManifest = nativeManifest;
    aot.selfHostLibrary = selfhost::library();
    auto ilModule = lower::lowerAheadOfTime(*astModule, diags, &inferred, &sources, aot);
    timer.mark("lower");
    if (diags.hasErrors() || !ilModule) return std::nullopt;
    storeCachedAotIl(in, sources, depLog, *ilModule);
    return ilModule;
}

}  // namespace bronze::cli
