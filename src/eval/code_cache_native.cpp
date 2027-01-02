// Native machine-code caching for folder-mode JS (`<key>.mod.<ext>` beside
// `<key>.bzc` in `code-cache`). Only active when built as the shared runtime
// (`BRONZE_EMBED_SHARED_BUILD`) so loaded images bind against the one process
// runtime rather than mapping a second runtime copy.

#include "eval/code_cache_internal.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <brass/core/leave_behind.hpp>
#include <brass/core/parallel_for.hpp>

#include "abi/bronze_abi.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/brass_backend_sections.h"
#include "codegen-brass/cold_companion.h"
#include "codegen-brass/module_image.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"
#include "eval/native_build.h"
#include "modules/modules.h"
#include "opt/pipeline/pipeline.h"
#include "runtime/host_fast_registry.h"
#include "runtime/module_registry.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "support/parallel.h"
#include "support/timings.h"

namespace bronze::eval::cache {

namespace {

using namespace bronze::eval::cache::detail;
namespace fs = std::filesystem;

#if defined(BRONZE_EMBED_SHARED_BUILD)
std::string nativeEntrySymbolFor(uint64_t bzcChecksum) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out = "bronze_u_";
    out.reserve(out.size() + 16);
    for (int i = 15; i >= 0; --i) {
        out.push_back(kHex[(bzcChecksum >> (i * 4)) & 0xFu]);
    }
    return out;
}
#endif

bool readBzcChecksumImpl(const fs::path& bzcPath, const Digest& expectedKey, uint64_t& outChecksum) {
    std::ifstream in(bzcPath, std::ios::binary);
    if (!in) return false;
    char buf[kHeaderSize];
    if (!in.read(buf, sizeof(buf))) return false;
    Cursor h(std::string_view(buf, sizeof(buf)));
    const uint32_t magic = h.u32();
    const uint32_t version = h.u32();
    const uint32_t abi = h.u32();
    (void)h.u32();
    const uint64_t keyLo = h.u64();
    const uint64_t keyHi = h.u64();
    (void)h.u64();
    const uint64_t checksum = h.u64();
    if (!h.ok() || magic != kMagic || version != kVersion || abi != BRONZE_ABI_FINGERPRINT ||
        keyLo != expectedKey.lo || keyHi != expectedKey.hi) {
        return false;
    }
    outChecksum = checksum;
    return true;
}

#if defined(BRONZE_EMBED_SHARED_BUILD)

std::chrono::milliseconds nativeBuildGraceDelay(size_t functionCount) {
    if (const char* env = std::getenv("BRONZE_CODE_CACHE_NATIVE_DELAY_MS")) {
        char* end = nullptr;
        long ms = std::strtol(env, &end, 10);
        if (end && end != env && ms >= 0) return std::chrono::milliseconds(ms);
    }
    // Small scripts (<= 64 functions) compile their native image in ~15 ms with
    // minimal CPU overhead; large multi-module app bundles wait past initial
    // first-frame startup so speculative AOT never contends with boot.
    if (functionCount > 0 && functionCount <= kSmallProgram) return std::chrono::milliseconds(0);
    return std::chrono::milliseconds(5000);
}

// Threads of a build, which nobody waits for: they are the system's last choice
// (makeThreadBackground), so a quarter of the machine is left to them.
size_t nativeBuildThreads() { return std::clamp<size_t>(std::thread::hardware_concurrency() / 4, 1, 8); }

// Sets `check` to admit the files the cached program was built from and no
// other: the host's own gate (EvalOptions::moduleAccessCheck) admitted those
// when it was loaded, and answers only in the app. False when any of them has
// changed since, so that the program would be another.
bool admitCachedFiles(const NativeBuildJob& job, modules::ModuleAccessCheck& check, std::string& why) {
    std::string bytes;
    why = "its cache entry is gone or damaged";
    if (!readWholeFile(entryFile(job.dir, job.key), bytes) || bytes.size() < kHeaderSize) return false;
    Cursor c(std::string_view(bytes).substr(kHeaderSize));
    (void)c.str();  // the result's name
    Provenance prov;
    if (!readProvenance(c, prov) || prov.files.empty()) return false;
    if (!verifyProvenance(prov, job.entryText, job.options.moduleRoots, nullptr, why)) return false;
    auto files = std::make_shared<std::unordered_set<std::string>>(prov.deps.filesRead.begin(),
                                                                   prov.deps.filesRead.end());
    files->insert(prov.deps.typeFilesRead.begin(), prov.deps.typeFilesRead.end());
    check = [files](const fs::path& p) -> std::string {
        std::error_code ec;
        if (files->count(p.generic_string()) || fs::is_directory(p, ec)) return {};
        return p.generic_string() + " is not one of the files the program was built from";
    };
    return true;
}

// The program of `job`, lowered and optimized as a module's; null when it was cancelled or is in error.
std::unique_ptr<il::Module> optimizedProgram(const NativeBuildJob& job, const std::atomic<bool>* cancel,
                                             const std::vector<std::string>& warmNames, DiagnosticSink& diags,
                                             support::PhaseTimer& timer) {
    const auto cancelled = [&] { return cancel && cancel->load(std::memory_order_acquire); };
    SourceSet sources;
    modules::ModuleOptions modOpts = bronze::eval::detail::moduleOptionsFor(job.options);
    modOpts.customLoader = {};  // (a program that used it is not cached; it is the page thread's)
    std::string why;
    if (!admitCachedFiles(job, modOpts.accessCheck, why)) {
        diags.error(Span{}, why);
        return nullptr;
    }
    auto astModule = modules::loadProgramSource(job.entryText, job.options.filename, sources, diags, modOpts);
    if (diags.hasErrors() || !astModule || cancelled()) return nullptr;

    std::unique_ptr<il::Module> ilModule = bronze::eval::detail::lowerProgram(
        *astModule, job.options, job.inputs, job.resName, diags, sources, /*aheadOfTime=*/true);
    if (!ilModule || cancelled()) return nullptr;
    timer.mark("native module: lowering");

    // Functions no run of a large bundle entered ride in ColdCompanion instead
    // of inflating background compile time and on-disk `.mod` size.
    if (!warmNames.empty() && ilModule->functions.size() > kSmallProgram) {
        std::unordered_set<std::string> warm(warmNames.begin(), warmNames.end());
        for (size_t i = 1; i < ilModule->functions.size(); ++i) {
            il::Function& fn = ilModule->functions[i];
            if (fn.isExternal || fn.blocks.empty() || fn.isEntryPoint) continue;
            if (!warm.count(fn.name)) fn.heat = il::Function::Heat::Never;
        }
    }

    opt::OptimizeOptions optOptions;
    optOptions.diags = &diags;
    optOptions.threads = job.options.buildThreads > 0 ? job.options.buildThreads : nativeBuildThreads();
    optOptions.cancel = cancel;
    optOptions.speculate.staticFallback = true;
    optOptions.speculate.hostFastLookup = &runtime::rtLookupHostFastDesc;
    if (!opt::optimizeModule(*ilModule, nullptr, optOptions).ok) return nullptr;
    timer.mark("native module: optimizing");
    return ilModule;
}

bool buildOneNativeModuleUnguarded(const NativeBuildJob& job, const std::atomic<bool>* cancel,
                                   std::string* errorOut) {
    const auto cancelled = [&] { return cancel && cancel->load(std::memory_order_acquire); };
    if (cancelled()) {
        if (errorOut) *errorOut = "cancelled";
        return false;
    }
    const fs::path finalPath = nativeModuleFile(job.dir, job.key);
    const std::string entrySym = nativeEntrySymbolFor(job.bzcChecksum);
    std::error_code ec;
    support::PhaseTimer timer(bronze::eval::detail::evalTimingsEnabled(), 2);

    DiagnosticSink diags;
    // As a throw does (buildOneNativeModule): the reason goes to stderr, the
    // first few errors of it.
    const auto refused = [&] {
        int shown = 0;
        for (const Diagnostic& d : diags.all()) {
            if (d.severity != Severity::Error) continue;
            if (errorOut && errorOut->empty()) *errorOut = d.message;
            if (shown++ == 3) break;
            std::fprintf(stderr, "bronze: code cache: native module for %s not built: %s\n",
                         job.options.filename.c_str(), d.message.c_str());
        }
        if (errorOut && errorOut->empty()) *errorOut = "native module build failed";
        return false;
    };
    // By what the runs before this one called (the entry's warm list).
    const std::vector<std::string> warmNames = loadWarmList(job.dir, job.key);
    auto ilModule = std::make_unique<il::Module>();
    if (loadOptimized(job.dir, job.key, job.bzcChecksum, warmNames.size(), *ilModule)) {
        timer.mark("native module: optimized before");
    } else {
        ilModule = optimizedProgram(job, cancel, warmNames, diags, timer);
        if (cancelled()) return false;
        if (!ilModule) return refused();
        const std::vector<std::string> texts = std::move(ilModule->sourceTexts);
        if (job.options.retainSource) ilModule->sourceTexts = texts;
        else ilModule->sourceTexts.clear();
        // A small one is built again sooner than it is read.
        if (ilModule->functions.size() > kSmallProgram) {
            storeOptimized(job.dir, job.maxBytes, job.key, job.bzcChecksum, warmNames.size(), *ilModule, texts,
                           job.options.retainSource);
            timer.mark("native module: storing it");
        }
        // What parsing and optimizing left, before the back end takes its own.
        brass::give_back_freed_memory(/*at_once=*/true);
    }
    const auto stopped = [&] {
        if (!cancelled()) return false;
        brass::leave_behind(std::move(ilModule));
        return true;
    };
    if (stopped()) return false;

    BrassBackend backend;
    backend.setEntrySymbol(entrySym);
    backend.setHostGlobals(job.inputs.hostGlobals);
    backend.setEmitDebugInfo(job.options.emitDebugInfo);
    backend.setDirectJsCalls(true);
    backend.setBuildThreads(job.options.buildThreads > 0 ? job.options.buildThreads : nativeBuildThreads());
    backend.setCancelFlag(cancel);
    backend.setHarvestEvidence(false);

    std::optional<brass::object::ObjectFile> obj = backend.buildObjectFile(*ilModule, diags);
    if (stopped()) return false;
    if (!obj) return refused();

    timer.mark("native module: machine code");

    fs::create_directories(job.dir, ec);
    static std::atomic<uint64_t> counter{0};
    const fs::path tmpPath =
        fs::path(job.dir) / (job.key.hex() + ".tmp" + std::to_string(processId()) + "_" +
                             std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + kNativeModExt);
    if (!codegen::writeModuleImage(std::move(*obj), tmpPath.string(), diags, entrySym, {}, {})) {
        fs::remove(tmpPath, ec);
        return refused();
    }

#ifdef __APPLE__
    // Validate ad-hoc LC_CODE_SIGNATURE and warm macOS AMFI's per-vnode cache
    // on the temp file BEFORE atomic rename so readers never hit an unsigned
    // image or a cold AMFI stall on the page thread.
    {
        std::string openErr;
        void* warm = bronze::eval::detail::openModuleImage(tmpPath, openErr);
        if (!warm) {
            if (errorOut) *errorOut = openErr.empty() ? "failed to open built native module" : openErr;
            fs::remove(tmpPath, ec);
            return false;
        }
        bronze::eval::detail::closeModuleImage(warm);
    }
#endif

    // Guard against races where a newer .bzc overwrote the cache while we built.
    uint64_t curChecksum = 0;
    if (!readBzcChecksumImpl(entryFile(job.dir, job.key), job.key, curChecksum) || curChecksum != job.bzcChecksum) {
        if (errorOut) *errorOut = "cache entry changed while building native module";
        fs::remove(tmpPath, ec);
        return false;
    }

    timer.mark("native module: writing");
    const uint64_t modSize = fs::file_size(tmpPath, ec);
    protectKey(job.dir, job.key.hex());
    fs::rename(tmpPath, finalPath, ec);
    if (ec) {
        // On Windows, another process may have published and mapped finalPath.
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        if (fs::is_regular_file(finalPath, rmEc)) return true;
        if (errorOut) *errorOut = "failed to move native module into place: " + ec.message();
        return false;
    }
    dropOptimized(job.dir, job.key);
    requestTrim(job.dir, job.maxBytes, job.key.hex(), diskBytes(modSize));
    return true;
}

// A native module is an optimisation the program runs without: a build that
// throws (a compiler bug the backend refuses to emit around) leaves no module
// and the program keeps its JIT code. It runs on the builder's own thread,
// where an uncaught exception would end the process. The failure is reported
// on stderr so the compiler bug is still seen.
bool buildOneNativeModule(const NativeBuildJob& job, const std::atomic<bool>* cancel = nullptr,
                          std::string* errorOut = nullptr) {
    try {
        return buildOneNativeModuleUnguarded(job, cancel, errorOut);
    } catch (const std::exception& e) {
        if (errorOut) *errorOut = e.what();
        std::fprintf(stderr, "bronze: code cache: native module for %s not built: %s\n",
                     job.options.filename.c_str(), e.what());
    } catch (...) {
        if (errorOut) *errorOut = "unknown exception";
        std::fprintf(stderr, "bronze: code cache: native module for %s not built: unknown exception\n",
                     job.options.filename.c_str());
    }
    return false;
}

}  // namespace

bool detail::buildNativeModuleHere(const NativeBuildJob& job, const std::atomic<bool>* cancel,
                                   std::string* errorOut) {
    return buildOneNativeModule(job, cancel, errorOut);
}

namespace {

struct NativeBuilder {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<NativeBuildJob> queue;
    std::unordered_set<std::string> seen;
    std::thread worker;
    std::atomic<bool> cancelCurrent{false};
    std::shared_ptr<NativeBuildProcess> process;  // of the build going on, when it has one
    bool stopping = false;
    bool busy = false;
    bool waitAllOnStop = false;

    // A large program's build goes to a process of its own, where there can be
    // one. A small one is done sooner than a process has started.
    void build(const NativeBuildJob& job) {
        if (!job.small() && nativeBuildsHaveProcess()) {
            std::string err;
            const std::shared_ptr<NativeBuildProcess> child = NativeBuildProcess::start(err);
            if (child) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (cancelCurrent.load(std::memory_order_acquire)) return;
                    process = child;
                }
                if (child->run(job, err)) {
                    std::error_code ec;
                    protectKey(job.dir, job.key.hex());
                    requestTrim(job.dir, job.maxBytes, job.key.hex(),
                                diskBytes(fs::file_size(nativeModuleFile(job.dir, job.key), ec)));
                }
                std::lock_guard<std::mutex> lock(mutex);
                process.reset();
            }
            // Not built here instead: the program runs without it, and the
            // next launch tries again.
            if (!err.empty()) {
                std::fprintf(stderr, "bronze: code cache: native module for %s not built: %s\n",
                             job.options.filename.c_str(), err.c_str());
            }
            return;
        }
        buildOneNativeModule(job, &cancelCurrent);
        // (A build called off is the process ending.)
        if (!job.small() && !cancelCurrent.load(std::memory_order_acquire)) {
            brass::give_back_freed_memory(/*at_once=*/true);
        }
    }

    void run() {
        brass::make_thread_background();
        makeThreadBackground(&brass::make_thread_background);
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            cv.wait(lock, [&] { return stopping || !queue.empty(); });
            if (queue.empty() && stopping) return;
            if (stopping && !waitAllOnStop) {
                queue.clear();
                return;
            }
            // Defer speculative background AOT builds past initial app boot so
            // they neither contend for CPU with first-frame startup nor stall
            // short-lived headless/CLI exits. Draining (`waitAllOnStop`) skips
            // the grace wait immediately.
            if (!stopping && !queue.empty()) {
                const auto readyAt = queue.front().readyAt;
                if (std::chrono::steady_clock::now() < readyAt) {
                    cv.wait_until(lock, readyAt, [&] { return stopping; });
                    if (stopping && !waitAllOnStop) {
                        queue.clear();
                        return;
                    }
                    if (queue.empty()) continue;
                }
            }
            NativeBuildJob job = std::move(queue.front());
            queue.pop_front();
            busy = true;
            lock.unlock();
            build(job);
            lock.lock();
            busy = false;
            cv.notify_all();
        }
    }
};

NativeBuilder& nativeBuilder() {
    static auto* b = new NativeBuilder();
    return *b;
}
#endif

}  // namespace

bool detail::readBzcChecksum(const fs::path& bzcPath, const Digest& expectedKey, uint64_t& outChecksum) {
    return readBzcChecksumImpl(bzcPath, expectedKey, outChecksum);
}

#if !defined(BRONZE_EMBED_SHARED_BUILD)
bool detail::buildNativeModuleHere(const NativeBuildJob&, const std::atomic<bool>*, std::string*) { return false; }
#endif

bool nativeCodeCacheEnabled() {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    const char* env = std::getenv("BRONZE_CODE_CACHE_NATIVE");
    if (env && (std::strcmp(env, "0") == 0 || std::strcmp(env, "false") == 0 || std::strcmp(env, "FALSE") == 0)) {
        return false;
    }
    return true;
#else
    return false;
#endif
}

static std::atomic<void (*)(const char*, const char*)> gModuleRefused{nullptr};

void setNativeModuleRefused(void (*fn)(const char* path, const char* why)) { gModuleRefused.store(fn); }

bool tryLoadNativeModule(const std::string& dir, const Digest& key, uint64_t bzcChecksum,
                         const std::string& resName, LoadedModule& out) {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    if (!nativeCodeCacheEnabled()) return false;
    const fs::path modPath = nativeModuleFile(dir, key);
    std::error_code ec;
    if (!fs::is_regular_file(modPath, ec)) return false;

    std::string error;
    void* image = bronze::eval::detail::openModuleImage(modPath, error);
    if (!image) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) {
            const std::string at = modPath.string();
            if (const auto fn = gModuleRefused.load()) {
                fn(at.c_str(), error.c_str());
            } else {
                std::fprintf(stderr, "bronze: code cache: a native module was not loaded (%s): %s\n", error.c_str(),
                             at.c_str());
            }
        }
        return false;
    }

    const std::string entrySym = nativeEntrySymbolFor(bzcChecksum);
    const auto* stamp = static_cast<const uint32_t*>(
        bronze::eval::detail::moduleImageSymbol(image, entrySym + "_abi_fingerprint"));
    if (!stamp || *stamp != BRONZE_ABI_FINGERPRINT) {
        bronze::eval::detail::closeModuleImage(image);
        fs::remove(modPath, ec);
        return false;
    }
    void* entry = bronze::eval::detail::moduleImageSymbol(image, entrySym);
    if (!entry) {
        bronze::eval::detail::closeModuleImage(image);
        fs::remove(modPath, ec);
        return false;
    }

    out.ok = true;
    out.why.clear();
    out.modulePath = modPath.string();
    out.resName = resName;
    out.entry = entry;
    out.icIdentity = bronze::eval::detail::moduleImageSymbol(image, entrySym + "_ic_identity");
    out.nativeImportsTable =
        bronze::eval::detail::moduleImageSymbol(image, entrySym + "_native_imports");
    out.moduleSlotCell = static_cast<const uint64_t*>(bronze::eval::detail::moduleImageSymbol(
        image, codegen::moduleSymbolName(entrySym, "__bronze_module_slot")));
    if (const auto* cold = static_cast<const uint64_t*>(
            bronze::eval::detail::moduleImageSymbol(image, codegen::coldEntriesSymbol(entrySym)))) {
        out.coldEntryCount = static_cast<uint32_t>(cold[0]);
        out.coldEntries = cold + 1;
    }
    return true;
#else
    (void)dir;
    (void)key;
    (void)bzcChecksum;
    (void)resName;
    (void)out;
    return false;
#endif
}

bool hasNativeModule(const std::string& dir, const Digest& key) {
    std::error_code ec;
    return fs::is_regular_file(nativeModuleFile(dir, key), ec);
}

void invalidateNativeModule(const std::string& dir, const Digest& key) {
    if (dir.empty()) return;
    std::error_code ec;
    fs::remove(nativeModuleFile(dir, key), ec);
    detail::dropOptimized(dir, key);
}

void scheduleNativeModuleBuild(const std::string& dir, uint64_t maxBytes, const Digest& key,
                               const std::string& resName, std::string_view entryText,
                               const EvalOptions& options, const bronze::eval::detail::CompileInputs& inputs,
                               size_t functionCount) {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    if (!nativeCodeCacheEnabled() || dir.empty()) return;
    uint64_t bzcChecksum = 0;
    if (!readBzcChecksumImpl(entryFile(dir, key), key, bzcChecksum)) return;
    const std::string entrySym = nativeEntrySymbolFor(bzcChecksum);

    const char* waitEnv = std::getenv("BRONZE_CODE_CACHE_NATIVE_WAIT");
    const bool syncWait = waitEnv && (std::strcmp(waitEnv, "1") == 0 || std::strcmp(waitEnv, "true") == 0);

    NativeBuilder& b = nativeBuilder();
    {
        std::lock_guard<std::mutex> lock(b.mutex);
        if (b.stopping) return;
        const std::string dedup = dir + "|" + key.hex() + "|" + entrySym;
        if (!b.seen.insert(dedup).second) return;
        if (!syncWait && b.queue.size() >= 16) return;
    }

    NativeBuildJob job;
    job.dir = dir;
    job.maxBytes = maxBytes;
    job.key = key;
    job.bzcChecksum = bzcChecksum;
    job.resName = resName;
    job.entryText = std::string(entryText);
    job.functionCount = functionCount;
    job.options = options;
    job.options.onProgress = {};
    // Of the realm of this thread, which the building one does not have.
    if (options.moduleRegistry && options.externalModules.empty() && !options.externalModulesCaptured) {
        job.options.externalModules = runtime::rtModuleRegistryPaths();
        job.options.runningModules = runtime::rtModuleRegistryRunning();
    }
    job.options.externalModulesCaptured = true;
    job.options.moduleHandleOut = nullptr;
    job.inputs = inputs;

    if (syncWait) {
        b.build(job);
        return;
    }

    std::lock_guard<std::mutex> lock(b.mutex);
    if (b.stopping) return;
    job.readyAt = std::chrono::steady_clock::now() + nativeBuildGraceDelay(functionCount);
    b.queue.push_back(std::move(job));
    if (!b.worker.joinable()) {
        b.worker = std::thread([&b] { b.run(); });
    }
    b.cv.notify_all();
#else
    (void)dir;
    (void)maxBytes;
    (void)key;
    (void)resName;
    (void)entryText;
    (void)options;
    (void)inputs;
    (void)functionCount;
#endif
}

int nativeModuleBuildsInFlight() {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    NativeBuilder& b = nativeBuilder();
    std::lock_guard<std::mutex> lock(b.mutex);
    return static_cast<int>(b.queue.size()) + (b.busy ? 1 : 0);
#else
    return 0;
#endif
}

void stopNativeModuleBuilds(bool drainQueue) {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    const char* waitEnv = std::getenv("BRONZE_CODE_CACHE_NATIVE_WAIT");
    if (waitEnv && (std::strcmp(waitEnv, "1") == 0 || std::strcmp(waitEnv, "true") == 0)) {
        drainQueue = true;
    }
    NativeBuilder& b = nativeBuilder();
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(b.mutex);
        if (!b.worker.joinable()) {
            b.queue.clear();
            b.seen.clear();
            return;
        }
        b.stopping = true;
        b.waitAllOnStop = drainQueue;
        if (!drainQueue) {
            b.queue.clear();
            b.cancelCurrent.store(true, std::memory_order_release);
            if (b.process) b.process->stop();
        }
        b.cv.notify_all();
        toJoin = std::move(b.worker);
    }
    if (toJoin.joinable()) toJoin.join();
    {
        std::lock_guard<std::mutex> lock(b.mutex);
        b.stopping = false;
        b.waitAllOnStop = false;
        b.cancelCurrent.store(false, std::memory_order_release);
        b.seen.clear();
    }
#else
    (void)drainQueue;
#endif
}

}  // namespace bronze::eval::cache
