// The loadable-module seam: what a host needs when its modules arrive as
// libraries it opened rather than objects it linked.
//
// Its own translation unit for the reason embed_run.cpp is one, inverted.
// That file is quarantined because it NAMES `bronze_main`, so anything linking
// it must define that symbol. Nothing here names a compiled symbol at all —
// the entry arrives as a pointer — which is exactly what makes these three
// usable from a host that has no linked module and may hold several loaded
// ones.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>

#include "abi/bronze_abi.h"
#include "embed/embed.h"
#include "runtime/exception.h"
#include "runtime/external_store.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/host_globals.h"
#include "runtime/ic_harvest.h"
#include "runtime/microtask.h"
#include "runtime/module_registry.h"
#include "runtime/rt_receivers.h"
#include "runtime/profile.h"
#include "runtime/rt_state.h"
#include "runtime/sampler.h"
#include "regex/regex_jit.h"
#include <brass/mir/module.hpp>

namespace bronze {
extern std::atomic<uint64_t> g_shapeTransitions;
}

namespace bronze::embed {

uint32_t abiFingerprint() { return BRONZE_ABI_FINGERPRINT; }

void setEnterJsHook(EnterJsHook hook) { bronze::rtSetEnterJsHook(hook); }

void setSourceSpans(const std::string& unit, std::vector<runtime::SourceSpan> spans) {
    runtime::setSourceSpans(unit, std::move(spans));
}

void setInterpretedFrameWalker(runtime::InterpretedFrameWalker walker) {
    runtime::rtSetInterpretedFrameWalker(walker);
}

namespace {
// The runtime's hook takes the op as a plain integer (the runtime does not
// see embed.h); this thread's embed-level hook is forwarded through one
// trampoline so the enum crosses exactly here.
thread_local PromiseRejectionHook t_rejectionHook = nullptr;
void rejectionTrampoline(uint32_t op, Value promise, Value reason) {
    if (t_rejectionHook != nullptr) {
        t_rejectionHook(static_cast<PromiseRejectionOperation>(op), promise, reason);
    }
}
}  // namespace

void setPromiseRejectionHook(PromiseRejectionHook hook) {
    t_rejectionHook = hook;
    runtime::rtSetRejectionHook(hook != nullptr ? &rejectionTrampoline : nullptr);
}

namespace {
thread_local std::function<void(std::function<void()>)> t_hostTaskPoster;

bool hostTaskTrampoline(Value job) {
    if (!t_hostTaskPoster) return false;
    auto held = std::make_shared<Persistent>(job);
    t_hostTaskPoster([held] {
        // The job reports its own listeners' throws (dispatchEvent does);
        // one out of the job itself has nowhere better to go than the log.
        CallResult r = call(held->get(), undefined(), {});
        if (r.thrown) std::fprintf(stderr, "bronze: a host task threw\n");
    });
    return true;
}
}  // namespace

void setHostTaskPoster(std::function<void(std::function<void()>)> post) {
    t_hostTaskPoster = std::move(post);
    runtime::rtSetHostTaskPoster(t_hostTaskPoster ? &hostTaskTrampoline : nullptr);
}

void setJobContextHooks(JobContextCapture capture, JobContextSwitch enter, JobContextSwitch leave) {
    runtime::JobContextHooks hooks;
    if (capture != nullptr && enter != nullptr && leave != nullptr) {
        hooks.capture = capture;
        hooks.enter = enter;
        hooks.leave = leave;
    }
    runtime::rtSetJobContextHooks(hooks);
}

void runEntry(ModuleEntry entry) {
    if (entry == nullptr) return;
    // The thread that runs a module's entry is the thread that runs its
    // compiled JS from then on — the fact the sampling profiler
    // (BRONZE_SAMPLE=1) needs and the one place a loaded module's home
    // thread is knowable. A no-op unless the sampler is armed.
    runtime::samplerNoteJsThread();
    // The root frame runMain opens, for the same reason: Rooted<> handles
    // inside runtime helpers register here, and a host calling in from its own
    // frame loop has no bronze frame on the stack. Generated code's own Values
    // are stack-map roots and need no frame.
    //
    // NOT the ABI check: the fingerprint the loader must compare is the
    // MODULE's stamp, and a module that arrived through dlopen carries it as a
    // separate symbol the loader resolves itself. Doing it here would mean
    // guessing the stamp's name from the entry's, which is the loader's fact,
    // not this function's.
    bronze::ShadowStackFrame root_frame;
    runtime::rtRunModuleEntry(entry);
    // A module whose top level queued a job has not finished running until the
    // job has — runMain's checkpoint, per module. Not from a lazy global's
    // init, which runs inside the program that read the name: the queue's jobs
    // are that program's, due at its own checkpoint.
    if (!runtime::rtInLazyGlobalInit()) {
        runtime::rtDrainMicrotasks();
        regex::RegexJitPlan::waitForPendingKernels();
    }
}

// The unload seam is one call each way because the mechanism lives with the
// spans it removes (rt_state.cpp): what belongs HERE is the contract, and
// embed.h carries it — the bracket discipline, the leak-the-image rule, and
// what "unload" does and does not free.
ModuleHandle beginModuleLoad() { return runtime::rtBeginModuleEpoch(); }
void endModuleLoad(ModuleHandle module) { runtime::rtEndModuleEpoch(module); }
void unloadModule(ModuleHandle module) { runtime::rtDropModuleEpoch(module); }
void clearModuleRegistry() { runtime::rtModuleRegistryClear(); }
bool invalidateModuleRegistryEntry(const std::string& path) {
    return runtime::rtModuleRegistryInvalidate(path);
}
bool lookupModuleRegistryEntry(const std::string& path, Value& out) {
    return runtime::rtModuleHasRun(path) && runtime::rtModuleLookup(path, out);
}
bool lookupModuleNamespace(const std::string& path, Value& out) {
    return lookupModuleRegistryEntry(path, out) && runtime::rtIsModuleNamespace(out);
}

void collectGarbage() { runtime::rtHeap().collect(); }

void adjustExternalMemory(int64_t delta) { runtime::rtAdjustExternalMemory(delta); }

size_t releaseIdleHeapMemory() {
    auto& heap = runtime::rtHeap();
    if (heap.gc().in_collection()) return 0;
    heap.collect_minor();
    return heap.gc().release_unused_young();
}

void collectYoungGarbage() {
    auto& heap = runtime::rtHeap();
    if (heap.gc().in_collection()) return;
    heap.collect_minor();
}

HeapPressure heapPressure() {
    const brass::gc::Heap& gc = runtime::rtHeap().gc();
    const brass::gc::HeapPressure p = gc.pressure();
    return {p.eden_used, p.eden_capacity, p.old_growth, p.full_threshold, gc.marking(), p.sweeping, p.unswept_blocks};
}

size_t releaseIdleCompiledBodies() { return brass::Module::release_idle_bodies(); }

size_t releaseIdleCompiledBodies(size_t budgetBytes, bool* finished) {
    return brass::Module::release_idle_bodies(budgetBytes, finished);
}

uint64_t relocationEpoch() { return runtime::rtHeap().relocation_epoch(); }

void bindThreadHeap() { (void)runtime::rtHeap(); }

void setProfileCalleeNamer(ProfileCalleeNamer namer) {
    runtime::profileSetCalleeNamer(namer);
}

void dumpProfileReport() {
    runtime::dumpProfileReport();
}

bool harvestInlineCaches(const void* identity, const std::string& path) {
    return runtime::rtIcHarvestConfigure(identity, path);
}

int writeInlineCacheHarvests() { return runtime::rtIcHarvestWriteAll(); }

RuntimeTelemetry getRuntimeTelemetry() {
    RuntimeTelemetry tel;
    auto& heap = runtime::rtHeap();
    tel.heapUsedBytes = heap.used_size();
    tel.heapCommittedBytes = heap.committed_size();
    tel.heapReservedBytes = heap.reserved_size();
    tel.gcCollections = heap.collection_count();
    tel.gcPauseNs = heap.last_pause_ns();
    tel.gcFullCollections = heap.full_collection_count();
    tel.shapeTransitions = bronze::g_shapeTransitions.load(std::memory_order_relaxed);
    return tel;
}

CompiledBodyStats getCompiledBodyStats() {
    const brass::Module::BodyStats bodies = brass::Module::body_stats();
    CompiledBodyStats stats;
    stats.built = bodies.built;
    stats.released = bodies.released;
    stats.liveBytes = bodies.live_bytes;
    return stats;
}

}  // namespace bronze::embed
