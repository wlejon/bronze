// Native machine-code caching for folder-mode JS (`<key>.mod.<ext>` beside
// `<key>.bzc` in `code-cache`). Only active when built as the shared runtime
// (`BRONZE_EMBED_SHARED_BUILD`) so loaded images bind against the one process
// runtime rather than mapping a second runtime copy.

#include "eval/code_cache_internal.h"

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

#include "abi/bronze_abi.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/brass_backend_sections.h"
#include "codegen-brass/cold_companion.h"
#include "codegen-brass/module_image.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"
#include "modules/modules.h"
#include "opt/pipeline/pipeline.h"
#include "runtime/host_fast_registry.h"
#include "support/diagnostics.h"
#include "support/source.h"

namespace bronze::eval::cache {

namespace {

using namespace bronze::eval::cache::detail;
namespace fs = std::filesystem;

constexpr const char* kNativeEntrySymbol = "bronze_unit";

struct NativeBuildJob {
    std::string dir;
    uint64_t maxBytes = 0;
    Digest key;
    std::string resName;
    std::string entryText;
    EvalOptions options;
    bronze::eval::detail::CompileInputs inputs;
};

#if defined(BRONZE_EMBED_SHARED_BUILD)
bool buildOneNativeModule(const NativeBuildJob& job) {
    const fs::path finalPath = nativeModuleFile(job.dir, job.key);
    std::error_code ec;
    if (fs::is_regular_file(finalPath, ec)) return true;

    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions modOpts = bronze::eval::detail::moduleOptionsFor(job.options);
    auto astModule = modules::loadProgramSource(job.entryText, job.options.filename, sources, diags, modOpts);
    if (diags.hasErrors() || !astModule) return false;

    std::unique_ptr<il::Module> ilModule = bronze::eval::detail::lowerProgram(
        *astModule, job.options, job.inputs, job.resName, diags, sources, /*aheadOfTime=*/true);
    if (!ilModule) return false;

    // If a warm list exists from a previous run of a large bundle, mark
    // never-entered functions cold so they ride in ColdCompanion instead of
    // inflating background compile time and on-disk `.mod` size.
    const std::vector<std::string> warmNames = loadWarmList(job.dir, job.key);
    if (!warmNames.empty() && ilModule->functions.size() > 64) {
        std::unordered_set<std::string> warm(warmNames.begin(), warmNames.end());
        for (size_t i = 1; i < ilModule->functions.size(); ++i) {
            il::Function& fn = ilModule->functions[i];
            if (fn.isExternal || fn.blocks.empty() || fn.isEntryPoint) continue;
            if (!warm.count(fn.name)) fn.heat = il::Function::Heat::Never;
        }
    }

    opt::OptimizeOptions optOptions;
    optOptions.diags = &diags;
    optOptions.threads = 1;
    optOptions.speculate.staticFallback = true;
    optOptions.speculate.hostFastLookup = &runtime::rtLookupHostFastDesc;
    const opt::OptimizeResult optimized = opt::optimizeModule(*ilModule, nullptr, optOptions);
    if (!optimized.ok) return false;

    if (!job.options.retainSource) ilModule->sourceTexts.clear();

    BrassBackend backend;
    backend.setEntrySymbol(kNativeEntrySymbol);
    backend.setHostGlobals(job.inputs.hostGlobals);
    backend.setEmitDebugInfo(job.options.emitDebugInfo);
    backend.setDirectJsCalls(true);
    backend.setBuildThreads(1);
    backend.setHarvestEvidence(false);

    std::optional<brass::object::ObjectFile> obj = backend.buildObjectFile(*ilModule, diags);
    if (!obj) return false;

    fs::create_directories(job.dir, ec);
    static std::atomic<uint64_t> counter{0};
    const fs::path tmpPath =
        fs::path(job.dir) / (job.key.hex() + ".tmp" + std::to_string(processId()) + "_" +
                             std::to_string(counter.fetch_add(1, std::memory_order_relaxed)) + kNativeModExt);
    if (!codegen::writeModuleImage(std::move(*obj), tmpPath.string(), diags, kNativeEntrySymbol, {}, {})) {
        fs::remove(tmpPath, ec);
        return false;
    }

#ifdef __APPLE__
    // Validate ad-hoc LC_CODE_SIGNATURE and warm macOS AMFI's per-vnode cache
    // on the temp file BEFORE atomic rename so readers never hit an unsigned
    // image or a cold AMFI stall on the page thread.
    {
        std::string openErr;
        void* warm = bronze::eval::detail::openModuleImage(tmpPath, openErr);
        if (!warm) {
            fs::remove(tmpPath, ec);
            return false;
        }
        bronze::eval::detail::closeModuleImage(warm);
    }
#endif

    const uint64_t modSize = fs::file_size(tmpPath, ec);
    protectKey(job.dir, job.key.hex());
    fs::rename(tmpPath, finalPath, ec);
    if (ec) {
        // On Windows, another process may have published and mapped finalPath.
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        return fs::is_regular_file(finalPath, rmEc);
    }
    requestTrim(job.dir, job.maxBytes, job.key.hex(), diskBytes(modSize));
    return true;
}

struct NativeBuilder {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<NativeBuildJob> queue;
    std::unordered_set<std::string> seen;
    std::thread worker;
    bool stopping = false;
    bool busy = false;
    bool waitAllOnStop = false;

    void run() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            cv.wait(lock, [&] { return stopping || !queue.empty(); });
            if (queue.empty() && stopping) return;
            if (stopping && !waitAllOnStop) {
                queue.clear();
                return;
            }
            NativeBuildJob job = std::move(queue.front());
            queue.pop_front();
            busy = true;
            lock.unlock();
            buildOneNativeModule(job);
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

bool tryLoadNativeModule(const std::string& dir, const Digest& key, const std::string& resName,
                         LoadedModule& out) {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    if (!nativeCodeCacheEnabled()) return false;
    const fs::path modPath = nativeModuleFile(dir, key);
    std::error_code ec;
    if (!fs::is_regular_file(modPath, ec)) return false;

    std::string error;
    void* image = bronze::eval::detail::openModuleImage(modPath, error);
    if (!image) return false;

    const auto* stamp = static_cast<const uint32_t*>(
        bronze::eval::detail::moduleImageSymbol(image, std::string(kNativeEntrySymbol) + "_abi_fingerprint"));
    if (!stamp || *stamp != BRONZE_ABI_FINGERPRINT) {
        bronze::eval::detail::closeModuleImage(image);
        return false;
    }
    void* entry = bronze::eval::detail::moduleImageSymbol(image, kNativeEntrySymbol);
    if (!entry) {
        bronze::eval::detail::closeModuleImage(image);
        return false;
    }

    out.ok = true;
    out.why.clear();
    out.modulePath = modPath.string();
    out.resName = resName;
    out.entry = entry;
    out.icIdentity = bronze::eval::detail::moduleImageSymbol(image, std::string(kNativeEntrySymbol) + "_ic_identity");
    out.nativeImportsTable =
        bronze::eval::detail::moduleImageSymbol(image, std::string(kNativeEntrySymbol) + "_native_imports");
    out.moduleSlotCell = static_cast<const uint64_t*>(bronze::eval::detail::moduleImageSymbol(
        image, codegen::moduleSymbolName(kNativeEntrySymbol, "__bronze_module_slot")));
    if (const auto* cold = static_cast<const uint64_t*>(
            bronze::eval::detail::moduleImageSymbol(image, codegen::coldEntriesSymbol(kNativeEntrySymbol)))) {
        out.coldEntryCount = static_cast<uint32_t>(cold[0]);
        out.coldEntries = cold + 1;
    }
    return true;
#else
    (void)dir;
    (void)key;
    (void)resName;
    (void)out;
    return false;
#endif
}

void scheduleNativeModuleBuild(const std::string& dir, uint64_t maxBytes, const Digest& key,
                               const std::string& resName, std::string_view entryText,
                               const EvalOptions& options, const bronze::eval::detail::CompileInputs& inputs) {
#if defined(BRONZE_EMBED_SHARED_BUILD)
    if (!nativeCodeCacheEnabled() || dir.empty()) return;
    const fs::path modPath = nativeModuleFile(dir, key);
    std::error_code ec;
    if (fs::is_regular_file(modPath, ec)) return;

    const char* waitEnv = std::getenv("BRONZE_CODE_CACHE_NATIVE_WAIT");
    const bool syncWait = waitEnv && (std::strcmp(waitEnv, "1") == 0 || std::strcmp(waitEnv, "true") == 0);

    NativeBuilder& b = nativeBuilder();
    {
        std::lock_guard<std::mutex> lock(b.mutex);
        if (b.stopping) return;
        const std::string dedup = dir + "|" + key.hex();
        if (!b.seen.insert(dedup).second) return;
        if (!syncWait && b.queue.size() >= 16) return;
    }

    NativeBuildJob job;
    job.dir = dir;
    job.maxBytes = maxBytes;
    job.key = key;
    job.resName = resName;
    job.entryText = std::string(entryText);
    job.options = options;
    job.options.onProgress = {};
    job.options.customModuleLoader = {};
    job.options.moduleHandleOut = nullptr;
    job.inputs = inputs;

    if (syncWait) {
        buildOneNativeModule(job);
        return;
    }

    std::lock_guard<std::mutex> lock(b.mutex);
    if (b.stopping) return;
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
        if (!drainQueue) b.queue.clear();
        b.cv.notify_all();
        toJoin = std::move(b.worker);
    }
    if (toJoin.joinable()) toJoin.join();
    {
        std::lock_guard<std::mutex> lock(b.mutex);
        b.stopping = false;
        b.waitAllOnStop = false;
        b.seen.clear();
    }
#else
    (void)drainQueue;
#endif
}

}  // namespace bronze::eval::cache
