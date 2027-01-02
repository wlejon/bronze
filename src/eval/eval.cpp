#include "eval/eval.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <brass/runtime/bytecode_warmer.hpp>
#include <brass/runtime/code_installer.hpp>
#include <brass/runtime/compile_pool.hpp>
#include <brass/runtime/multi_tier_pipeline.hpp>

#include "ast/ast.h"
#include "il/print.h"
#include "il/verifier.h"
#include "codegen-brass/brass_backend.h"
#include "codegen-brass/tier_functions.h"
#include "embed/embed.h"
#include "embed/embed_debug.h"
#include "eval/code_cache.h"
#include "eval/eval_internal.h"
#include "eval/jit_tier2_specializer.h"
#include "lex/lexer.h"
#include "modules/modules.h"
#include "lower/lower.h"
#include "lower/native_manifest.h"
#include "parse/parser.h"
#include "regex/regex_jit.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/host_fast_registry.h"
#include "runtime/host_globals.h"
#include "runtime/module_instance.h"
#include "runtime/module_registry.h"
#include "runtime/native_registry.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "support/tier_policy.h"
#include "support/timings.h"
#include "types/infer.h"
#include "wasm/api/install.h"

namespace bronze::eval {

namespace {

using detail::CompileInputs;
using detail::evalTimingsEnabled;
using detail::gatherInputs;
using detail::moduleOptionsFor;
using detail::reportProgress;

static std::vector<std::shared_ptr<BrassTieredProgram>>& retainedPrograms() {
    static auto* list = new std::vector<std::shared_ptr<BrassTieredProgram>>();
    return *list;
}
static std::unordered_set<const BrassTieredProgram*>& retainedSet() {
    static auto* set = new std::unordered_set<const BrassTieredProgram*>();
    return *set;
}
static std::vector<std::weak_ptr<BrassTieredProgram>>& liveDynamicPrograms() {
    static auto* list = new std::vector<std::weak_ptr<BrassTieredProgram>>();
    return *list;
}
static std::mutex g_programsMutex;
static std::mutex g_jitCompileMutex;

// The programs compiled with EvalOptions::shareAcrossThreads, by everything
// their compile read (sharedProgramKey). Guarded by g_jitCompileMutex.
struct SharedProgram {
    std::weak_ptr<BrassTieredProgram> program;
    std::string resName;
    std::shared_ptr<BrassTieredProgram> kept;  // null with EvalOptions::freedWithThreads
};
static std::unordered_map<std::string, SharedProgram>& sharedPrograms() {
    static auto* map = new std::unordered_map<std::string, SharedProgram>();
    return *map;
}
// The shared-program keys some thread is compiling now, and the condition a
// thread asking for one of them waits on. Guarded by g_jitCompileMutex.
static std::unordered_set<std::string>& sharedInFlight() {
    static auto* set = new std::unordered_set<std::string>();
    return *set;
}
static std::condition_variable& sharedInFlightCv() {
    static auto* cv = new std::condition_variable();
    return *cv;
}
static std::atomic<uint64_t> s_evalCounter{0};

// At exit, no retained or live dynamic program may still be compiling in the
// background: a compile worker would be running brass while the process tears
// brass's statics down. Queued compiles are dropped, the ones in flight finish,
// and the process's compile pool stops.
void stopRetainedBackgroundCompiles() {
    if (brass::runtime::process_exiting()) return;
    stopBackgroundCompiles();
    brass::runtime::CompilePool::shared().shutdown();
}

void ensureAtExitCompileStop() {
    static std::once_flag atExitOnce;
    std::call_once(atExitOnce, [] { std::atexit(&stopRetainedBackgroundCompiles); });
}

void trackDynamicProgram(const std::shared_ptr<BrassTieredProgram>& program) {
    if (!program) return;
    ensureAtExitCompileStop();
    std::lock_guard<std::mutex> lock(g_programsMutex);
    auto& dyn = liveDynamicPrograms();
    if (dyn.size() >= 64) {
        std::erase_if(dyn, [](const std::weak_ptr<BrassTieredProgram>& w) { return w.expired(); });
    }
    dyn.push_back(program);
}

// Warm lists (code_cache.h, brass/runtime/bytecode_warmer.hpp): a program
// compiled with the code cache records the order its functions first ran in
// (for kWarmWindow after the first), and the list is stored beside its entry
// when the host stops its compiles or the process exits. The next run that
// hits the entry hands the list to the program's warmer, which builds those
// functions' Tier-0 bytecode on kWarmThreads threads of its own while the
// program starts.
//
// The window is an hour, not the first seconds: a function first called
// minutes in (a game's first fight, a dialog's first opening) builds its body
// and bytecode on the calling thread, several milliseconds of one frame, and
// the list is how the next run has it built beforehand.
constexpr std::chrono::milliseconds kWarmWindow{3600000};
constexpr size_t kWarmMaxNames = 20000;
constexpr unsigned kWarmThreads = 2;

struct WarmRecord {
    std::weak_ptr<BrassTieredProgram> program;
    const BrassTieredProgram* raw = nullptr;
    std::string dir;
    cache::Digest key;
};
static std::mutex g_warmMutex;
static std::vector<WarmRecord>& warmRecords() {
    static auto* list = new std::vector<WarmRecord>();
    return *list;
}

void armWarmList(const std::shared_ptr<BrassTieredProgram>& program, const std::string& dir,
                 const cache::Digest& key, bool hit) {
    if (!program || dir.empty() || !program->mirModule()) {
        return;
    }
    {
        // A program shared across threads comes back from each compile.
        std::lock_guard<std::mutex> lock(g_warmMutex);
        // (And one freed may have left its address to this one.)
        std::erase_if(warmRecords(), [](const WarmRecord& r) { return r.program.expired(); });
        for (const WarmRecord& r : warmRecords()) {
            if (r.raw == program.get()) return;
        }
        warmRecords().push_back({program, program.get(), dir, key});
    }
    brass::runtime::BytecodeWarmer& warmer = program->dispatchTable().pipeline().bytecode_warmer();
    if (hit) {
        std::vector<std::string> names = cache::loadWarmList(dir, key);
        if (!names.empty()) warmer.warm(*program->mirModule(), std::move(names), kWarmThreads);
    }
    warmer.start_recording(kWarmWindow, kWarmMaxNames);
}

void saveWarmLists() {
    std::lock_guard<std::mutex> lock(g_warmMutex);
    for (const WarmRecord& r : warmRecords()) {
        std::shared_ptr<BrassTieredProgram> program = r.program.lock();
        if (!program) continue;
        brass::runtime::BytecodeWarmer& warmer = program->dispatchTable().pipeline().bytecode_warmer();
        warmer.stop();
        // A function the warmer built ahead may never be interpreted this
        // run (its caller's optimized code inlined it, which it can once the
        // body is there), so it is not in the log; left off the list, the
        // next run would build it on its first call again. What the last
        // list named stays, after what ran.
        std::vector<std::string> names = warmer.first_use_log();
        if (!names.empty()) {
            std::unordered_set<std::string> have(names.begin(), names.end());
            for (std::string& old : cache::loadWarmList(r.dir, r.key)) {
                if (names.size() >= kWarmMaxNames) break;
                if (have.insert(old).second) names.push_back(std::move(old));
            }
        }
        cache::storeWarmList(r.dir, r.key, names);
    }
    warmRecords().clear();
}

// Everything a compile reads: two compiles with the same key produce the
// same program. Each field is length-prefixed, so no two keys run together.
std::string sharedProgramKey(const EvalOptions& options,
                             const std::vector<std::string>& hostGlobals, const std::string& manifestJson,
                             const SourceSet& sources) {
    std::string key;
    auto field = [&](std::string_view s) {
        key += std::to_string(s.size());
        key += ':';
        key.append(s.data(), s.size());
    };
    field(options.filename);
    field(options.entryResolvesAs.string());
    field(options.retainSource ? "src" : "nosrc");
    field(options.emitDebugInfo ? "dbg" : "nodbg");
    field(options.evalCode ? "eval:" + *options.evalCode : "script");
    const modules::ModuleOptions modOpts = moduleOptionsFor(options);
    field(modOpts.publishModules ? (modOpts.publishEntry ? "pub+entry" : "pub") : "nopub");
    field(modOpts.customLoader ? "custom-loader" : "no-custom");
    field(modOpts.settings.key());
    for (const auto& ext : modOpts.extraExtensions) field(ext);
    for (const auto& ext : modOpts.externalModules) field(ext);
    field("|globals");
    for (const auto& g : hostGlobals) field(g);
    field("|natives");
    field(manifestJson);
    for (const auto& ne : runtime::rtNativeEntries()) {
        if (ne.mirModule) {
            field(ne.path);
            field(ne.mirFunction);
            field(std::to_string(reinterpret_cast<uintptr_t>(ne.mirModule.get())));
            field(std::to_string(ne.mirExpectedEpoch));
        }
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        const SourceBuffer& buf = sources.at(static_cast<uint16_t>(i));
        field(buf.name());
        field(buf.text());
    }
    return key;
}

// The code-cache key of a compile (code_cache.h says what goes in), or none
// when the options ask for no cache or this binary cannot be identified. A
// compile to be harvested (`harvest`) keeps IL a module build lowers (the
// ahead-of-time front end, the self-hosted library, the module's result
// name), so its entry is keyed apart: the environment part adds "harvest"
// and the module material (code_cache.h moduleKeyMaterial), and the two
// kinds of entry never serve each other.
std::optional<cache::Digest> codeCacheKey(const EvalOptions& options, const modules::ModuleOptions& modOpts,
                                          const CompileInputs& in, std::string_view entryText, bool harvest) {
    if (options.codeCacheDir.empty()) return std::nullopt;
    const std::string& process = cache::processKeyMaterial();
    if (process.empty()) return std::nullopt;
    if (!harvest) return detail::programKey(process, options, modOpts, in, entryText);
    const std::string material = process + "|harvest|" + cache::moduleKeyMaterial();
    return detail::programKey(material, options, modOpts, in, entryText);
}

// Where a compile that missed the cache stores what it lowered.
struct CacheStore {
    const std::string* dir = nullptr;
    uint64_t maxBytes = 0;
    cache::Digest key;
    const modules::DependencyLog* deps = nullptr;
};

// A block some later one goes back to.
bool hasLoop(const il::Function& fn) {
    for (const il::Block& b : fn.blocks) {
        for (const il::Instruction& inst : b.instructions) {
            if ((inst.target.block != il::kNoBlock && inst.target.block <= b.id) ||
                (inst.elseTarget.block != il::kNoBlock && inst.elseTarget.block <= b.id)) {
                return true;
            }
        }
    }
    return false;
}

// The one compile path: the program lowered to IL (or the IL a cache hit
// supplies), then handed to the tiered engine at the options' tier (the
// process default when unset). With shareAcrossThreads, a program compiled
// before from the same inputs is reused (EvalOptions says when), and
// `resName` becomes its result name.
std::shared_ptr<BrassTieredProgram> compileUnit(
    std::unique_ptr<ast::Module> astModule,
    std::unique_ptr<il::Module> ilModule,
    const EvalOptions& options,
    const CompileInputs& in,
    std::string& resName,
    DiagnosticSink& diags,
    SourceSet& sources,
    CompiledScript& res,
    const CacheStore* store) {

    if (!astModule && !ilModule) return nullptr;
    // The lock guards the shared-program table, and nothing else: inference,
    // lowering and the tiered backend keep no state between compiles (lazy
    // bodies already build concurrently with other compiles), so one thread's
    // compile — a worker booting its module graph — must not stall another
    // thread's `import()`, eval or script for its whole duration. The
    // whole-program optimizing tier is the exception and stays serialized.
    std::unique_lock<std::mutex> compileLock(g_jitCompileMutex);
    const std::vector<std::string>& hostGlobals = in.hostGlobals;
    // An app's first run, compiled to be harvested (EvalOptions::
    // harvestOutPath): lowered as a module build of the program lowers, so
    // the harvest names its sites as that build numbers them, and its code
    // counts what a module made to be harvested counts.
    const bool evidence = !options.harvestOutPath.empty();

    const bool share = options.shareAcrossThreads && !evidence;
    std::string shareKey;
    // A shared program compiles once: a second thread asking for the same key
    // while the first compiles waits for that compile, not for every compile.
    struct InFlightClaim {
        std::unique_lock<std::mutex>& lock;
        const std::string* key = nullptr;
        ~InFlightClaim() {
            if (!key) return;
            if (!lock.owns_lock()) lock.lock();
            sharedInFlight().erase(*key);
            sharedInFlightCv().notify_all();
        }
    } claim{compileLock};
    if (share) {
        shareKey = sharedProgramKey(options, hostGlobals, in.manifestJson, sources);
        sharedInFlightCv().wait(compileLock, [&] { return !sharedInFlight().count(shareKey); });
        sharedInFlight().insert(shareKey);
        claim.key = &shareKey;
        auto it = sharedPrograms().find(shareKey);
        if (it != sharedPrograms().end()) {
            std::shared_ptr<BrassTieredProgram> shared = it->second.program.lock();
            if (shared && !runtime::rtThreadHasModuleInstance(shared->moduleSlotCell())) {
                resName = it->second.resName;
                return shared;
            }
        }
    }
    compileLock.unlock();
    support::PhaseTimer timer(evalTimingsEnabled(), 2);
    if (!ilModule) {
        ilModule = detail::lowerProgram(*astModule, options, in, resName, diags, sources,
                                        /*aheadOfTime=*/evidence);
        if (!ilModule) return nullptr;

        if (store && store->deps && !store->deps->usedCustomLoader) {
            cache::store(*store->dir, store->maxBytes, store->key, resName, sources, *store->deps, *ilModule);
            timer.mark("cache store");
        }
        if (!options.retainSource) {
            ilModule->sourceTexts.clear();
        }
    }

    const uint64_t evalId = s_evalCounter.fetch_add(1, std::memory_order_relaxed);
    const std::string entrySym = "__bronze_dyn_entry_" + std::to_string(evalId);

    TieredEngineConfig config;
    config.entrySymbol = entrySym;
    config.hostGlobals = hostGlobals;
    config.emitDebugInfo = options.emitDebugInfo;
    config.perThreadModuleData = share;
    // The programs runProgramAndCollectResult retains: what a host loads as a
    // module, or shares across threads, or asks to keep.
    using Tiers = support::TierPolicy::Tiers;
    const Tiers tiers = support::tierPolicy().tiers;
    if (const char* v = std::getenv("BRONZE_VERIFY");
        v != nullptr && v[0] != '\0' && std::string_view(v) != "0") {
        if (!il::verify(*ilModule, diags)) return nullptr;
    }

    bool hasSpeculableFn = false;
    if (!evidence) {
        for (const auto& fn : ilModule->functions) {
            if (fn.isExternal || fn.blocks.empty() || fn.isCoroutineBody()) continue;
            // The top level runs once: rebuilt only where it has a loop to
            // enter (jit_osr_entry.cpp).
            if (!fn.isEntryPoint || hasLoop(fn)) {
                hasSpeculableFn = true;
                break;
            }
        }
    }
    const bool definesFunction =
        std::any_of(ilModule->functions.begin(), ilModule->functions.end(),
                    [](const il::Function& fn) { return !fn.isExternal && (!fn.isEntryPoint || fn.isCoroutineBody()); });
    config.livesForProcess = options.moduleHandleOut != nullptr || share || options.livesForProcess ||
                             (options.livesWithFunctions && definesFunction);
    config.harvestEvidence = evidence;
    config.enableLiveTier2Spec =
        !evidence && hasSpeculableFn && tiers != Tiers::Interpreted;
    std::shared_ptr<const il::Module> sharedIl(ilModule.release());
    config.sharedIlModule = sharedIl;

    support::PhaseTimer codegenTimer(detail::evalTimingsEnabled(), 1);
    std::unique_ptr<BrassTieredProgram> compiled = BrassTieredEngine(config).compile(*sharedIl, diags);
    if (!compiled) return nullptr;
    if (config.enableLiveTier2Spec) {
        installLiveTier2Specializer(*compiled, sharedIl, entrySym);
    }
    std::shared_ptr<BrassTieredProgram> program(
        compiled.release(), [](BrassTieredProgram* p) {
            if (!p) return;
            if (!brass::runtime::process_exiting()) p->stopBackgroundCompilation();
            runtime::rtForgetModuleImage(p->moduleSlotCell());
            delete p;
        });
    codegenTimer.mark("codegen");
    if (evidence) {
        res.harvestIdentity = program->icIdentity();
        res.harvestOutPath = options.harvestOutPath;
    }
    // Bind the program's import table from the registry it was compiled
    // against, before anything runs. The entry rebinds on its own first
    // instruction and would be FATAL on a gap; doing it here first turns a
    // native unregistered between compile and run into a diagnostic naming
    // it instead. A compile against a captured manifest may be on a thread
    // with no registry at all: the running thread binds it instead
    // (runCompiledScript).
    if (!sharedIl->nativeImports.empty()) {
        if (in.deferNativeBind) {
            res.deferredNativeTable = entrySym + "_native_imports";
        } else {
            void* table = program->symbolAddress(entrySym + "_native_imports");
            std::vector<std::string> missing;
            if (!table || !embed::bindNativeImports(table, &missing)) {
                std::string msg = "native imports unbound: the host registered no native for";
                for (const auto& m : missing) msg += "\n  " + m;
                if (!table) msg += "\n  (the program's import table symbol is missing)";
                diags.error(Span{}, msg);
                return nullptr;
            }
        }
    }
    if (share) {
        if (!compileLock.owns_lock()) compileLock.lock();
        std::erase_if(sharedPrograms(), [](const auto& kv) { return kv.second.program.expired(); });
        sharedPrograms()[shareKey] = SharedProgram{program, resName, options.freedWithThreads ? nullptr : program};
    }
    return program;
}

embed::CallResult runProgramAndCollectResult(
    std::shared_ptr<BrassTieredProgram> program,
    const std::string& resName,
    const EvalOptions& options) {
    embed::ModuleHandle* const moduleHandleOut = options.moduleHandleOut;
    const bool freedWithThreads = options.freedWithThreads;
    // For promise jobs, once it has run.
    const bool checkpoint = !options.evalCode && !options.madeByImport;

    auto* programPtr = program.get();
    // A program whose functions are entered directly must outlive every thread
    // that runs it (BrassTieredProgram::entersDirectly), so it is retained
    // whatever the caller handed in.
    const bool hostManaged =
        moduleHandleOut || options.moduleHandle || programPtr->perThreadData() || programPtr->entersDirectly();
    const bool escapable = programPtr->hasEscapableCode();

    const auto leave = [](void* owner, Heap& heap) { static_cast<BrassTieredProgram*>(owner)->leaveHeap(heap); };
    if (hostManaged) {
        void (*ending)(void*) = [](void* owner) {
            auto* p = static_cast<BrassTieredProgram*>(owner);
            p->stopBackgroundCompilation();
            p->dispatchTable().pipeline().bytecode_warmer().stop();
        };
        runtime::rtKeepForThread(
            program, leave,
            freedWithThreads && !moduleHandleOut ? ending : nullptr);
    }

    uint64_t epoch = 0;
    if (moduleHandleOut) {
        epoch = embed::beginModuleLoad();
        *moduleHandleOut = epoch;
        retainProgram(std::move(program));
    } else if (options.moduleHandle) {
        epoch = options.moduleHandle;
        runtime::rtResumeModuleEpoch(epoch);
        retainProgram(std::move(program));
    } else if (freedWithThreads && programPtr->perThreadData()) {
        // Kept by its threads alone (above). Its functions may be entered
        // directly all the same: whoever calls one is on such a thread, and
        // what has latched its code (functions, inline caches) is that
        // thread's and gone before it.
        trackDynamicProgram(program);
    } else if (hostManaged) {
        retainProgram(std::move(program));
    } else {
        epoch = runtime::rtBeginModuleEpoch();
        if (escapable) {
            trackDynamicProgram(program);
            runtime::rtRegisterDynamicModule(epoch, program, programPtr->codeTokens(), leave);
        }
    }

    // The entry's value — a module with top-level await returns its promise —
    // is held across the drain, which runs the whole rest of such a module
    // and so collects: a raw copy of the bits would name the promise's
    // pre-collection address by the time isPromise reads its shape.
    // A top-level throw is caught here and handed back after the checkpoint:
    // jobs the top level queued before it threw still run.
    auto endEpoch = [&]() {
        if (epoch != 0) runtime::rtEndModuleEpoch(epoch);
    };
    auto cleanupUnescaping = [&]() {
        if (!hostManaged && !escapable && epoch != 0) {
            runtime::rtDropModuleEpoch(epoch);
        }
    };

    Value entryOut = Value::fromUndefined();
    bool threw = false;
    // A compartment's termination (runtime/compartment.h) passes rtTryCatch
    // and every JS catch: the epoch still ends here, and a program nothing
    // retains drops its spans, which name cells of the code `program` frees
    // as the unwind leaves this frame.
    try {
        embed::Persistent outcome;
        {
            bronze::ShadowStackFrame stackFrame;
            embed::debug::ProgramRun debugged;
            threw = runtime::rtTryCatch(
                [&] { entryOut = Value(programPtr->run().as_u64()); }, entryOut);
            outcome.set(entryOut);
            if (threw) debugged.threw(outcome.get());
        }
        if (!threw && embed::isPromise(outcome.get())) {
            outcome.set(detail::endOfAsyncProgram(outcome.get(), resName, options));
        }
        entryOut = outcome.get();
        if (checkpoint) {
            embed::Persistent entryVal{entryOut};
            embed::drainMicrotasks();
            entryOut = entryVal.get();
        }
    } catch (...) {
        endEpoch();
        cleanupUnescaping();
        throw;
    }
    embed::Persistent entryVal{entryOut};
    endEpoch();

    if (threw) {
        cleanupUnescaping();
        return embed::CallResult{entryVal.get(), /*thrown=*/true};
    }

    if (entryVal.get().isObject() && embed::isPromise(entryVal.get())) {
        cleanupUnescaping();
        return embed::CallResult{entryVal.get(), /*thrown=*/false};
    }

    embed::GlobalValue g = embed::globalValue(resName);
    embed::Persistent result{g.found ? g.value : embed::undefined()};

    embed::GlobalValue glob = embed::globalValue("globalThis");
    if (glob.found) {
        embed::deleteProperty(glob.value, resName);
    }

    cleanupUnescaping();
    return embed::CallResult{result.get(), /*thrown=*/false};
}

std::unique_ptr<CompiledScript> newScript(const EvalOptions& /*options*/) {
    auto res = std::make_unique<CompiledScript>();
    const uint64_t evalId = s_evalCounter.fetch_add(1, std::memory_order_relaxed);
    res->resName = "__bronze_eval_res_" + std::to_string(evalId);
    return res;
}

void finishScript(CompiledScript& res, DiagnosticSink& diags, const SourceSet& sources) {
    res.success = res.program != nullptr || !res.plan.steps.empty();
    if (!res.success) res.errorMessage = diags.render(sources);
}

// `new Function(...)`'s source, compiled as a script that stores the function
// on the global object under a fresh name; returns it and removes the name.
Value evalFunctionSource(const std::string& prefix, const std::string& params, std::string_view body) {
    const uint64_t fnId = s_evalCounter.fetch_add(1, std::memory_order_relaxed);
    const std::string fnName = "__bronze_dyn_fn_" + std::to_string(fnId);
    const std::string fnCode = "globalThis." + fnName + " = " + prefix + params + "\n) {\n" + std::string(body) + "\n};";

    embed::CallResult cr = evalScript(fnCode, EvalOptions{.filename = "<Function>"});
    if (cr.thrown) runtime::rtThrow(cr.value);

    embed::GlobalValue g = embed::globalValue(fnName);
    if (!g.found) {
        return runtime::rtThrowSyntaxError("Function: created function was not found");
    }

    embed::Persistent fnObj{g.value};

    embed::GlobalValue glob = embed::globalValue("globalThis");
    if (glob.found) {
        embed::deleteProperty(glob.value, fnName);
    }

    return fnObj.get();
}

const char* functionPrefix(runtime::DynamicFunctionKind kind) {
    switch (kind) {
        case runtime::DynamicFunctionKind::Generator: return "function* anonymous(";
        case runtime::DynamicFunctionKind::Async: return "async function anonymous(";
        case runtime::DynamicFunctionKind::AsyncGenerator: return "async function* anonymous(";
        case runtime::DynamicFunctionKind::Ordinary:
        default: return "function anonymous(";
    }
}

}  // namespace

void retainProgram(std::shared_ptr<BrassTieredProgram> program) {
    if (!program) return;
    ensureAtExitCompileStop();
    std::lock_guard<std::mutex> lock(g_programsMutex);
    // A program shared across threads is run, and retained, by each.
    if (!retainedSet().insert(program.get()).second) return;
    retainedPrograms().push_back(std::move(program));
}

int nativeBuildsInFlight() { return cache::nativeModuleBuildsInFlight(); }

void stopBackgroundCompiles() {
    saveWarmLists();
    cache::stopNativeModuleBuilds();
    // A short run's one store would otherwise leave with its trim unfinished,
    // and a cache filled by short runs would never be trimmed.
    cache::waitForTrims();
    std::vector<std::shared_ptr<BrassTieredProgram>> toStop;
    {
        std::lock_guard<std::mutex> lock(g_programsMutex);
        toStop = retainedPrograms();
        for (const auto& w : liveDynamicPrograms()) {
            if (auto p = w.lock()) toStop.push_back(std::move(p));
        }
        liveDynamicPrograms().clear();
    }
    for (auto& program : toStop) program->stopBackgroundCompilation();
    regex::RegexJitPlan::waitForPendingKernels();
}

void endThreadPrograms() { runtime::rtThreadEnding(); }

void clearRetainedPrograms() {
    {
        std::lock_guard<std::mutex> compileLock(g_jitCompileMutex);
        sharedPrograms().clear();
    }
    std::lock_guard<std::mutex> lock(g_programsMutex);
    retainedSet().clear();
    retainedPrograms().clear();
    liveDynamicPrograms().clear();
}

void captureThreadInputs(EvalOptions& options) {
    if (options.hostGlobals.empty()) {
        for (const auto& entry : runtime::rtHostGlobalEntries()) options.hostGlobals.push_back(entry.first);
    }
    if (options.moduleRegistry && !options.externalModulesCaptured) {
        if (options.externalModules.empty()) {
            options.externalModules = runtime::rtModuleRegistryPaths();
            options.runningModules = runtime::rtModuleRegistryRunning();
        }
        options.externalModulesCaptured = true;
    }
    if (!options.nativeManifestJson) {
        options.nativeManifestJson = embed::hostNativeNames().empty() ? std::string() : embed::nativeManifestJson();
    }
}

namespace {

// compileScript and compileFile: the entry is `entryText`, read from `path`
// when `fromFile`. `entryKnown` is false only for a file that could not be
// read up front, which then compiles without the cache and fails as it would
// have.
std::unique_ptr<CompiledScript> compileEntry(std::string_view entryText, bool entryKnown, bool fromFile,
                                             const std::string& path, const EvalOptions& options,
                                             bool allowNativeCache = true) {
    auto res = newScript(options);
    SourceSet sources;
    DiagnosticSink diags;
    support::PhaseTimer timer(evalTimingsEnabled(), 2);
    CompileInputs in;
    if (!gatherInputs(options, in, diags)) {
        finishScript(*res, diags, sources);
        return res;
    }
    modules::ModuleOptions modOpts = moduleOptionsFor(options);
    if (DebugScriptSink sink = embed::debug::scriptSink()) {
        detail::installSnippetCompiler();
        modOpts.debugScripts = std::move(sink);
        // Made for the thread that runs the program, as it starts.
        if (std::find(in.hostGlobals.begin(), in.hostGlobals.end(), kDebuggerGlobal) == in.hostGlobals.end()) {
            in.hostGlobals.push_back(kDebuggerGlobal);
        }
    }
    modules::DependencyLog deps;
    // A compile to be harvested lowers as a module build does (compileUnit)
    // and names its result as that build names it; its cache entry is keyed
    // apart (codeCacheKey), and what it stores is IL only, so a hit is armed
    // and counted by the compile that follows exactly as a miss is.
    const bool evidence = !options.harvestOutPath.empty();
    if (options.moduleRegistry && !options.part && !evidence && !options.classicScript && !options.evalCode) {
        modOpts.plan = &res->plan;
        res->compileStep = [text = std::string(fromFile ? "" : entryText), fromFile, path](const EvalOptions& step) {
            return fromFile ? compileFile(path, step) : compileScript(text, step);
        };
    }
    const bool persistentForNative =
        !evidence && allowNativeCache &&
        (options.livesForProcess || options.moduleHandleOut != nullptr || options.shareAcrossThreads ||
         options.publishTopLevel || options.livesWithFunctions);
    // An import() of a path made at run time is kept with the modules it brings
    // (an app's larger part, loaded once it is wanted); one that only binds what
    // is loaded has nothing to build.
    const auto worthBuilding = [&](size_t fnCount) { return !options.livesWithFunctions || fnCount > 1; };
    if (evidence && entryKnown) res->resName = detail::moduleResName(options, modOpts, in, entryText);
    const std::optional<cache::Digest> key =
        entryKnown ? codeCacheKey(options, modOpts, in, entryText, evidence) : std::nullopt;
    if (key) {
        // Deterministic, so the name the stored IL carries is the name this
        // compile would have chosen.
        if (!evidence) res->resName = "__bronze_eval_res_c" + key->hex().substr(0, 16);
        cache::Hit hit;
        std::string why;
        const auto brought = [&] {
            if (options.codeCacheBrought.empty() || !persistentForNative || !cache::hasNativeModule(options.codeCacheBrought, *key))
                return false;
            return cache::load(options.codeCacheBrought, *key, entryText, modOpts.moduleRoots, options.retainSource, hit,
                               why, /*allowNative=*/true, modOpts.accessCheck) && hit.hasNativeModule;
        };
        if (brought()) {
            timer.mark("brought code");
            res->cacheStatus = CodeCacheStatus::Hit;
            res->cacheNote = "came with the program";
            res->resName = hit.resName;
            res->nativeModule = std::move(hit.nativeModule);
            res->nativeFallbackEntryText = std::string(entryText);
            res->success = true;
            reportProgress(options, "done", 1.0);
            return res;
        }
        hit = {};
        if (cache::load(options.codeCacheDir, *key, entryText, modOpts.moduleRoots, options.retainSource, hit, why,
                        persistentForNative, modOpts.accessCheck)) {
            timer.mark("cache load");
            reportProgress(options, "cache", 0.80);
            res->cacheStatus = CodeCacheStatus::Hit;
            res->resName = hit.resName;
            if (hit.hasNativeModule && hit.nativeModule) {
                res->nativeModule = std::move(hit.nativeModule);
                res->nativeFallbackEntryText = std::string(entryText);
                res->success = true;
                reportProgress(options, "done", 1.0);
                return res;
            }
            res->program = compileUnit(nullptr, std::move(hit.module), options, in, res->resName, diags,
                                       hit.sources, *res, nullptr);
            armWarmList(res->program, options.codeCacheDir, *key, /*hit=*/true);
            if (persistentForNative && res->program && !diags.hasErrors()) {
                ensureAtExitCompileStop();
                const size_t fnCount = res->program->mirModule() ? res->program->mirModule()->function_count() : 0;
                if (worthBuilding(fnCount))
                    cache::scheduleNativeModuleBuild(options.codeCacheDir, options.codeCacheMaxBytes, *key,
                                                     res->resName, entryText, options, in, fnCount);
            }
            finishScript(*res, diags, hit.sources);
            reportProgress(options, "done", 1.0);
            return res;
        }
        res->cacheStatus = CodeCacheStatus::Miss;
        res->cacheNote = why;
        modOpts.dependencyLog = &deps;
    }
    auto astModule = fromFile ? modules::loadProgram(path, sources, diags, modOpts)
                              : modules::loadProgramSource(std::string(entryText), options.filename, sources, diags,
                                                           modOpts);
    timer.mark("load+parse");
    reportProgress(options, "load", 0.07);
    if (!diags.hasErrors() && astModule) {
        const CacheStore store{&options.codeCacheDir, options.codeCacheMaxBytes, key ? *key : cache::Digest{}, &deps};
        res->program = compileUnit(std::move(astModule), nullptr, options, in, res->resName, diags, sources, *res,
                                   key ? &store : nullptr);
        if (key) {
            armWarmList(res->program, options.codeCacheDir, *key, /*hit=*/false);
            if (persistentForNative && !options.nativeOnceReused && res->program && !deps.usedCustomLoader &&
                !diags.hasErrors()) {
                ensureAtExitCompileStop();
                const size_t fnCount = res->program->mirModule() ? res->program->mirModule()->function_count() : 0;
                if (worthBuilding(fnCount))
                    cache::scheduleNativeModuleBuild(options.codeCacheDir, options.codeCacheMaxBytes, *key,
                                                     res->resName, entryText, options, in, fnCount);
            }
        }
    }
    finishScript(*res, diags, sources);
    reportProgress(options, "done", 1.0);
    return res;
}

// What a compile for the debugger leaves out: neither its code nor what its
// run measures is the program's own.
bool withoutDebugged(const EvalOptions& options, EvalOptions& out) {
    if (options.codeCacheDir.empty() && options.harvestOutPath.empty()) return false;
    if (!embed::debug::scriptSink()) return false;
    out = options;
    out.codeCacheDir.clear();
    out.harvestOutPath.clear();
    return true;
}

}  // namespace

std::unique_ptr<CompiledScript> compileScript(std::string_view source, const EvalOptions& options) {
    if (source.empty()) {
        auto res = std::make_unique<CompiledScript>();
        res->success = true;
        return res;
    }
    if (EvalOptions uncached; withoutDebugged(options, uncached)) return compileScript(source, uncached);
    return compileEntry(source, /*entryKnown=*/true, /*fromFile=*/false, options.filename, options);
}

std::unique_ptr<CompiledScript> compileFile(const std::string& filePath, const EvalOptions& options) {
    if (EvalOptions uncached; withoutDebugged(options, uncached)) return compileFile(filePath, uncached);
    std::string text;
    bool known = false;
    if (!options.codeCacheDir.empty() || !options.harvestOutPath.empty()) {
        std::ifstream in(filePath, std::ios::binary);
        if (in) {
            std::ostringstream ss;
            ss << in.rdbuf();
            text = ss.str();
            known = true;
        }
    }
    return compileEntry(text, known, /*fromFile=*/true, filePath, options);
}

namespace {

// `import.meta.resolve` answers with the import map and settings of the
// program last started here that has any; an eval() inside it has none.
void answerModuleResolve(const EvalOptions& options) {
    const bool program = options.livesForProcess || options.moduleRegistry || options.moduleHandleOut ||
                         options.shareAcrossThreads;
    if (program && options.importsAtRun) detail::noteImportingProgram(options);
    if (!program && runtime::rtModuleResolveHost()) return;
    runtime::rtSetModuleResolveHost(
        [roots = options.moduleRoots, extensions = options.extraModuleExtensions, settings = options.settings,
         as = options.entryResolvesAs, entry = options.filename](
            const std::string& specifier, const std::string& referrer, std::string& error) {
            const std::filesystem::path from = !as.empty() && referrer == entry ? as : std::filesystem::path(referrer);
            return modules::resolveForProgram(specifier, from, roots, extensions, settings, error);
        });
}

}  // namespace

namespace {
embed::CallResult runCompiled(std::unique_ptr<CompiledScript> script, const EvalOptions& options);

}

embed::CallResult runCompiledScript(std::unique_ptr<CompiledScript> script, const EvalOptions& options) {
    bronze::ShadowStackFrame rootFrame;
    if (script && !script->plan.steps.empty()) {
        answerModuleResolve(options);
        return detail::evaluateInSteps(options, std::move(*script));
    }
    embed::CallResult result = runCompiled(std::move(script), options);
    if (result.thrown && options.moduleRegistry) runtime::rtModuleUnitFailed(detail::unitOf(options), result.value);
    return result;
}

namespace {

embed::CallResult runCompiled(std::unique_ptr<CompiledScript> script, const EvalOptions& options) {
    answerModuleResolve(options);
    if (!script) {
        return embed::CallResult{embed::undefined(), false};
    }

    if (!script->success) {
        std::string err = !script->errorMessage.empty() ? script->errorMessage : "compilation failed";
        Value syntaxErr;
        runtime::rtTryCatch([&] { runtime::rtThrowSyntaxError(err); }, syntaxErr);
        return embed::CallResult{syntaxErr, /*thrown=*/true};
    }

    if (script->nativeModule && script->nativeModule->ok) {
        const LoadedModule& mod = *script->nativeModule;
        // Same-(thread, realm) re-entry without unloadModule would alias mutated
        // `.data` on this thread; fall back cleanly to the tiered engine on IL.
        if (mod.moduleSlotCell && runtime::rtThreadHasModuleInstance(mod.moduleSlotCell)) {
            auto fallback = compileEntry(script->nativeFallbackEntryText, /*entryKnown=*/true, /*fromFile=*/false,
                                         options.filename, options, /*allowNativeCache=*/false);
            return runCompiled(std::move(fallback), options);
        }
        if (mod.nativeImportsTable) {
            std::vector<std::string> missing;
            if (!embed::checkNativeImports(mod.nativeImportsTable, &missing)) {
                std::string msg = "native imports unbound: the host registered no native for";
                for (const auto& m : missing) msg += "\n  " + m;
                Value err;
                runtime::rtTryCatch([&] { runtime::rtThrowSyntaxError(msg); }, err);
                return embed::CallResult{err, /*thrown=*/true};
            }
        }
        return runModule(mod, options);
    }

    if (!script->program) {
        return embed::CallResult{embed::undefined(), false};
    }
    // A compile against a captured manifest left its import table to the
    // thread that runs it: bound here, from this thread's registry, before
    // the entry's first instruction needs it.
    if (!script->deferredNativeTable.empty()) {
        void* table = script->program->symbolAddress(script->deferredNativeTable);
        std::vector<std::string> missing;
        if (!table || !embed::bindNativeImports(table, &missing)) {
            std::string msg = "native imports unbound: the host registered no native for";
            for (const auto& m : missing) msg += "\n  " + m;
            if (!table) msg += "\n  (the program's import table symbol is missing)";
            Value err;
            runtime::rtTryCatch([&] { runtime::rtThrowSyntaxError(msg); }, err);
            return embed::CallResult{err, /*thrown=*/true};
        }
    }
    // Before the entry, whose init registers the caches the harvest reads.
    if (script->harvestIdentity) embed::harvestInlineCaches(script->harvestIdentity, script->harvestOutPath);
    return runProgramAndCollectResult(std::move(script->program), script->resName, options);
}

}  // namespace

embed::CallResult evalScript(std::string_view source, const EvalOptions& options) {
    auto script = compileScript(source, options);
    return runCompiledScript(std::move(script), options);
}

embed::CallResult evalFile(const std::string& filePath, const EvalOptions& options) {
    auto script = compileFile(filePath, options);
    return runCompiledScript(std::move(script), options);
}

Value evalScriptDirect(std::string_view source, const EvalOptions& options) {
    embed::CallResult cr = evalScript(source, options);
    if (cr.thrown) runtime::rtThrow(cr.value);
    return cr.value;
}

Value evalFunction(runtime::DynamicFunctionKind kind, std::span<const Value> args) {
    std::string params;
    std::string body;
    for (size_t i = 0; i < args.size(); ++i) {
        const bool last = (i + 1 == args.size());
        std::string text;
        if (args[i].isUndefined()) {
            text = "undefined";
        } else {
            text = embed::toUtf8(args[i]);
        }
        if (last) {
            body = std::move(text);
        } else {
            if (!params.empty()) params += ",";
            params += text;
        }
    }
    return evalFunctionSource(functionPrefix(kind), params, body);
}

Value evalFunction(std::span<const std::string> params, std::string_view body,
                   runtime::DynamicFunctionKind kind) {
    std::string paramList;
    for (size_t i = 0; i < params.size(); ++i) {
        if (i > 0) paramList += ",";
        paramList += params[i];
    }
    return evalFunctionSource(functionPrefix(kind), paramList, body);
}

// Installed by whoever means to run dynamic code — `bronze run` / `bronze -e`
// (cli/run.cpp) and the eval tests — and by NOTHING else. The shared runtime
// carries the eval library, and a `bronze build` executable is the host plus
// that runtime: its `Function("...")` must stay the refusal the AOT contract
// promises (builtin_function.cpp), not a JIT that happens to be in the same
// DLL. A host that wants dynamic code asks for it, as bro does through
// embed::setDynamicFunctionHook.
//
// `WebAssembly` comes with them for an executable of the static libraries; the
// shared runtime has it from the start, for a built program and a host alike.
void installDefaultDynamicHooks() {
    wasm::installWebAssembly();
    auto evalHook = [](Value source, const std::string& scope) -> Value {
        return evalScriptDirect(embed::toUtf8(source), EvalOptions{.filename = "<eval>", .evalCode = scope});
    };

    auto funcHook = [](runtime::DynamicFunctionKind kind, std::span<const Value> args) -> Value {
        return evalFunction(kind, args);
    };

    runtime::rtSetDefaultDynamicEvalHost(evalHook);
    runtime::rtSetDefaultDynamicFunctionHost(funcHook);
    embed::setDynamicEvalHook(evalHook);
    embed::setDynamicFunctionHook(funcHook);
    runtime::rtSetDefaultDynamicImportHost(detail::answerImport);
}

}  // namespace bronze::eval
