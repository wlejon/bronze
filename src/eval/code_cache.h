#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "embed/embed.h"
#include "il/il.h"
#include "modules/modules.h"
#include "support/source.h"

// The on-disk code cache behind EvalOptions::codeCacheDir.
//
// WHAT IS STORED. One file per compiled program (`<key>.bzc`), holding the
// program's IL as lowering finished it (il/serialize.h) and what that IL was
// built from: the name and a 128-bit digest of every source file the module
// graph read, plus the graph's non-textual dependencies (modules.h,
// DependencyLog). A hit skips parsing, inference and lowering — the front end,
// nearly all of a cold compile — and hands the IL to the tiered engine, which
// still lowers function bodies to MIR lazily, one at a time, on first call.
//
// THE KEY. Everything else a compile reads, hashed: the IL format version, the
// runtime's ABI fingerprint, the identity of the binary doing the compiling
// (its path, size and modification time, so any rebuild of the compiler is a
// new key space), the entry's name and text, the entry-resolution path, the
// module roots, the module-registry flags and the externals it names, the host
// globals, the natives manifest, whether
// function source is retained, and every `BRONZE_*` environment variable (the
// lowering's switches), minus BRONZE_TIMINGS. The IL is the same across runs,
// guarded method inlining included (eval_front.cpp, inlineGuardedFor).
// frames of the bodies it runs.
//
// SAFETY. A file is used only when its header, key, length and payload checksum
// all match and every recorded source file still hashes to its digest and every
// dependency still resolves as recorded; anything else — no file, a key
// collision, a truncated or damaged file, an edited source — is a miss, and the
// program compiles from source and replaces the entry. Writes go to a temporary
// file renamed into place, so a reader never sees half an entry.
//
// BOUND. Everything the cache writes counts toward the byte limit at the space
// it takes on disk (whole 4 KiB units): entries, their warm lists, and writes
// in progress. A store that takes the directory past the limit — by what the
// process last saw there plus what it stored since; the first store of a
// process always looks — has a background thread delete the least recently
// used entries, each with its warm list, down to 7/8 of the limit (a hit
// refreshes its entry's modification time). The compiling thread never walks
// the directory.
namespace bronze::eval {
struct EvalOptions;
struct LoadedModule;
namespace detail {
struct CompileInputs;
}  // namespace detail
}  // namespace bronze::eval

namespace bronze::eval::cache {

struct Digest {
    uint64_t lo = 0;
    uint64_t hi = 0;
    bool operator==(const Digest& o) const { return lo == o.lo && hi == o.hi; }
    bool operator!=(const Digest& o) const { return !(*this == o); }
    std::string hex() const;
};

Digest hashBytes(std::string_view bytes);

// One named input of a key and the digest of the fields it added.
struct KeyPart {
    std::string name;
    Digest digest;
};

// Accumulates length-prefixed fields, so no two keys run together. part()
// names the fields that follow it (the key itself is the same with or without
// names), so a module record can say which input differs when a key does.
class KeyBuilder {
public:
    void field(std::string_view s);
    void part(std::string_view name);
    Digest finish() const { return hashBytes(material_); }
    std::vector<KeyPart> parts() const;

private:
    std::string material_;
    std::vector<std::pair<std::string, size_t>> partStarts_;
};

// The part of every key that describes this process rather than the program:
// format version, ABI fingerprint, binary identity, BRONZE_* environment.
// Empty when the binary cannot be identified — then nothing is cached.
const std::string& processKeyMaterial();

// A valid entry, ready to compile from — or already backed by a cached native
// shared module (`hasNativeModule == true`, skipping IL decode and JIT).
struct Hit {
    std::unique_ptr<il::Module> module;
    SourceSet sources;
    std::string resName;
    bool hasNativeModule = false;
    std::shared_ptr<LoadedModule> nativeModule;
};

// Looks up `key`. `entryText` is the text of file 0 (the entry), which the
// caller already holds. False, with `why` set, on any miss.
// `accessCheck`, when set, is asked about every file the entry was built from
// before any is read: a refusal is a miss, and the compile that follows
// reports it where the file is imported.
bool load(const std::string& dir, const Digest& key, std::string_view entryText,
          const std::vector<modules::ModuleRoot>& moduleRoots, bool retainSource, Hit& out, std::string& why,
          bool allowNative = true, const modules::ModuleAccessCheck& accessCheck = {});

// Writes the entry for `key` and has the directory trimmed to `maxBytes` (see
// BOUND), off this thread. Failures are silent: a cache that cannot be
// written is a cache that misses.
void store(const std::string& dir, uint64_t maxBytes, const Digest& key, const std::string& resName,
           const SourceSet& sources, const modules::DependencyLog& deps, const il::Module& module);

// Blocks until every trim the process's stores asked for has finished.
BRONZE_EMBED_API void waitForTrims();

// ---------------------------------------------------------------------------
// Module records: what a script compiled AHEAD OF TIME to a loadable module
// (eval.h, buildModule) was built from, kept in a file beside the module.
//
// The same provenance an entry carries — the digest of every source file the
// graph read and the graph's dependency log — under a key built like an
// entry's, plus the program's result name, its entry symbol and the module's
// file name (bare: the record and the module travel together). No IL: the
// module holds the program compiled. A host asks readModuleRecord whether the
// module is still the program a compile of the same text and options would
// build, and compiles instead when it is not.
// ---------------------------------------------------------------------------

struct ModuleRecord {
    std::string resName;
    std::string entrySymbol;
    std::string moduleFile;
};

// The process half of a module record's key: the format version, the ABI
// fingerprint and the BRONZE_* environment. Not the compiling binary's
// identity, as an entry's key has: a module is machine code against an ABI,
// and outlives the build of the compiler that wrote it for exactly as long as
// the ABI stays the same.
const std::string& moduleKeyMaterial();

// Written to a temporary file and renamed over `path`. False, with `err` set,
// when it could not be.
// `parts` are the key's named inputs (KeyBuilder::parts), kept so a reader
// whose key differs can name the inputs that do.
bool writeModuleRecord(const std::filesystem::path& path, const Digest& key, const std::vector<KeyPart>& parts,
                       const ModuleRecord& record, const SourceSet& sources, const modules::DependencyLog& deps,
                       std::string& err);

// True when the record at `path` was written under `key` and every source and
// resolution it lists is unchanged (`entryText` is the entry's text). False,
// with `why` set, on any difference or a missing or damaged record; a key
// that differs is reported with the names of the `parts` that differ.
bool readModuleRecord(const std::filesystem::path& path, const Digest& key, const std::vector<KeyPart>& parts,
                      std::string_view entryText, const std::vector<modules::ModuleRoot>& moduleRoots,
                      ModuleRecord& out, std::string& why);

// The entry's warm list (`<key>.bzw`, text): the functions a run of the
// program first called, in order, which the next run builds Tier-0 bytecode
// for ahead of its calls (brass::runtime::BytecodeWarmer). Stored only
// beside an entry that exists, and trimmed with it; a missing or foreign
// file loads as an empty list.
std::vector<std::string> loadWarmList(const std::string& dir, const Digest& key);
void storeWarmList(const std::string& dir, const Digest& key, const std::vector<std::string>& names);

// Native machine-code caching (`<key>.mod.<ext>` beside `<key>.bzc`).
bool nativeCodeCacheEnabled();
bool hasNativeModule(const std::string& dir, const Digest& key);
bool tryLoadNativeModule(const std::string& dir, const Digest& key, uint64_t bzcChecksum,
                         const std::string& resName, LoadedModule& out);
void invalidateNativeModule(const std::string& dir, const Digest& key);
void scheduleNativeModuleBuild(const std::string& dir, uint64_t maxBytes, const Digest& key,
                               const std::string& resName, std::string_view entryText,
                               const EvalOptions& options, const bronze::eval::detail::CompileInputs& inputs,
                               size_t functionCount = 0);
BRONZE_EMBED_API void stopNativeModuleBuilds(bool drainQueue = false);
// Queued and building now (eval.h's nativeBuildsInFlight).
int nativeModuleBuildsInFlight();
// eval.h's onNativeModuleRefused.
void setNativeModuleRefused(void (*fn)(const char* path, const char* why));

}  // namespace bronze::eval::cache
