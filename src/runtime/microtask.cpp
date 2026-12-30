// The microtask queue and the unhandled-rejection registry. What a job DOES
// lives in promise.cpp (the two job bodies are promise semantics); what is
// here is the order they run in, the roots that keep their captures alive,
// and the report for a rejection nothing ever handled.

#include "runtime/microtask.h"

#include <cstdio>
#include <deque>
#include <vector>

#include "runtime/atomics_wait.h"
#include "runtime/background_task.h"
#include "runtime/event_hooks.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_state.h"
#include "runtime/stack_locals.h"
#include "runtime/weak_ref.h"

namespace bronze::runtime {

namespace {

// One queued job: a kind and up to three captured Values. A flat struct
// rather than a closure so the root source below can walk every capture
// without knowing which kind it is looking at.
struct Job {
    enum Kind : uint32_t { ReactionFulfill, ReactionReject, Thenable };
    uint32_t kind;
    Value v0;  // reaction: handler      thenable: the promise being resolved
    Value v1;  // reaction: capability   thenable: the thenable
    Value v2;  // reaction: argument     thenable: its `then` method
};

// A deque, because the two operations are push-back and pop-front and both
// pointers and iterators into it are never held across a mutation — the drain
// copies a job out before popping it.
thread_local std::deque<Job> g_queue;

// Rejected promises with no handler yet, in rejection order — which is the
// order they are reported in, so the report is deterministic. A vector and a
// linear scan: parking is rare (it is the error path) and the registry is
// almost always empty or one deep.
thread_local std::vector<Value> g_parked;

struct CheckpointCall {
    void (*fn)(void*);
    void* data;
};
thread_local std::vector<CheckpointCall> g_checkpoints;

// All three are per STACK (stack_locals.h): a compartment's fiber has queues
// of its own, which its entries drain before they return (compartment.cpp), so
// one compartment's jobs never run inside another's turn or the host's.
std::deque<Job>& queueRef() { return g_queue; }
std::vector<Value>& parkedRef() { return g_parked; }
std::vector<CheckpointCall>& checkpointRef() { return g_checkpoints; }
const int g_queueLocal = registerStackLocalBox<std::deque<Job>, &queueRef>();
const int g_parkedLocal = registerStackLocalBox<std::vector<Value>, &parkedRef>();
[[maybe_unused]] const int g_checkpointLocal = registerStackLocalBox<std::vector<CheckpointCall>, &checkpointRef>();

// The embedder's report sink (rtSetRejectionHook); null = stderr.
thread_local RejectionHook g_rejectionHook = nullptr;

// Registered on FIRST USE, not at static initialization, for the reason
// exception.cpp's ensureExceptionRoots records: rtHeap() lives in another
// translation unit, and registering into it from a static initializer here
// is the initialization-order fiasco.
//
// The queue and the registry are the collector's ONLY view of an enqueued
// job's captures: a reaction enqueued by an already-settled promise has left
// the promise's own reaction lists, and nothing on any frame holds it.
void ensureQueueRoots() {
    Heap& heap = rtHeap();
    static thread_local bool registered = false;
    if (!registered) {
        registered = true;
        heap.add_root_source([](const Heap::RootVisitor& visit) {
            for (Job& job : g_queue) {
                visit(job.v0);
                visit(job.v1);
                visit(job.v2);
            }
            for (Value& promise : g_parked) visit(promise);
            // The queues and registries of the thread's switched-out stacks.
            forEachSwitchedStackLocal(g_queueLocal, [&](void* box) {
                for (Job& job : *static_cast<std::deque<Job>*>(box)) {
                    visit(job.v0);
                    visit(job.v1);
                    visit(job.v2);
                }
            });
            forEachSwitchedStackLocal(g_parkedLocal, [&](void* box) {
                for (Value& promise : *static_cast<std::vector<Value>*>(box)) visit(promise);
            });
        });
    }
}

thread_local bool g_rejectionReported = false;

// The report for one promise nothing handled. Stderr, so an oracle case can
// still pin stdout byte-for-byte around it; `Uncaught` is not borrowed
// because this is a different fact — the value was never thrown, it is a
// rejection the program ignored.
void reportParkedRejections() {
    if (g_parked.empty()) return;
    if (g_rejectionHook != nullptr) {
        // HTML "notify about rejected promises": the embedder decides what a
        // report is. Only the promises parked NOW are reported in this pass —
        // the hook may run code that parks more, and those are appended past
        // `n`, left for the next checkpoint. Each is taken off the registry
        // into a frame root before the call, so the hook can allocate freely.
        const size_t n = g_parked.size();
        for (size_t i = 0; i < n && !g_parked.empty(); ++i) {
            Rooted<Value> promise{g_parked.front()};
            g_parked.erase(g_parked.begin());
            promise.get().asObject<ObjectHeader>()->setInternalSlot(PromiseSlot::Reported,
                                                                    Value::fromBool(true));
            const Value reason = rtPromiseResultOf(promise.get());
            g_rejectionHook(0, promise.get(), reason);
        }
        return;
    }
    std::fflush(stdout);
    // Drain by popping and rooting each promise so rtPromiseRejectionText()
    // cannot invalidate iterators by allocating or parking new rejections.
    while (!g_parked.empty()) {
        Rooted<Value> promise{g_parked.front()};
        g_parked.erase(g_parked.begin());
        const std::string text = rtPromiseRejectionText(promise.get());
        std::fprintf(stderr, "Unhandled promise rejection: %s\n", text.c_str());
        g_rejectionReported = true;
    }
    std::fflush(stderr);
}

}  // namespace

bool rtRejectionReported() noexcept { return g_rejectionReported; }

void rtEnqueueReactionJob(Value handler, Value capability, Value argument, bool rejected) {
    ensureQueueRoots();
    g_queue.push_back(Job{rejected ? Job::ReactionReject : Job::ReactionFulfill, handler,
                          capability, argument});
}

void rtEnqueueThenableJob(Value promise, Value thenable, Value thenFn) {
    ensureQueueRoots();
    g_queue.push_back(Job{Job::Thenable, promise, thenable, thenFn});
}

bool rtMicrotasksPending() {
    return !g_queue.empty() || rtHasReadyAsyncAtomicsWaiters() || rtBackgroundTaskReady();
}

void rtDrainMicrotasks() {
    // The synchronous half of the program is itself a job, and it has just
    // ended: 9.13 ClearKeptObjects runs "when no ECMAScript code is running",
    // so whatever a `WeakRef.prototype.deref` in the main script pinned is
    // released HERE and can be collected from now on. Doing it at the top of
    // the drain rather than at the bottom is what lets a cleanup callback fire
    // in the same drain for an object the main script deref'd.
    rtClearKeptObjects();
    rtDrainAsyncAtomicsWaiters();
    while (!g_queue.empty() || rtHasReadyAsyncAtomicsWaiters() || rtFinalizationCleanupPending() ||
           rtWebTimersPending() || rtBackgroundTaskReady() || rtBackgroundTasksHoldDrain()) {
        // A FinalizationRegistry cleanup job is a HOST job (26.2.1.2's caller is
        // the host, not the language), so it runs at a checkpoint the microtask
        // queue has already reached quiescence at — a cleanup callback must
        // never be interleaved with a promise reaction the program was already
        // waiting on. It may enqueue microtasks of its own, which the outer loop
        // then drains before the next batch of cleanups.
        if (g_queue.empty()) {
            rtDrainAsyncAtomicsWaiters();
            if (!g_queue.empty()) continue;
            if (rtFinalizationCleanupPending()) {
                rtRunFinalizationCleanupJob();
                rtClearKeptObjects();
                continue;
            }
            // A finished background task is a job of the host's as well. While
            // one still runs that this drain waits for, a timer that comes due
            // first goes first.
            if (rtBackgroundTasksHoldDrain()) rtWaitForBackgroundTask(rtNextWebTimerMs());
            if (rtBackgroundTaskReady()) {
                rtFinishBackgroundTasks();
                rtClearKeptObjects();
                continue;
            }
            if (!rtWebTimersPending()) {
                if (rtBackgroundTasksHoldDrain()) continue;
                break;
            }
            rtRunDueWebTimers();
            rtClearKeptObjects();
            continue;
        }
        // The in-flight job's captures move from the queue (rooted by the
        // source above) into these frame roots BEFORE the pop — at no point
        // is the job's data outside the collector's view, and the job body
        // may allocate freely.
        Rooted<Value> v0{g_queue.front().v0};
        Rooted<Value> v1{g_queue.front().v1};
        Rooted<Value> v2{g_queue.front().v2};
        const uint32_t kind = g_queue.front().kind;
        g_queue.pop_front();

        // Every job body settles a promise with what its callback threw
        // rather than letting it escape (that IS 27.2.2.1 step 1.e-1.g). A
        // throw that still reaches here has no caller to propagate to: it is
        // reported and the drain goes on.
        Value caught;
        const bool threw = rtTryCatch(
            [&] {
                switch (kind) {
                    case Job::ReactionFulfill:
                        rtRunReactionJob(v0, v1, v2, /*rejected=*/false);
                        break;
                    case Job::ReactionReject:
                        rtRunReactionJob(v0, v1, v2, /*rejected=*/true);
                        break;
                    case Job::Thenable:
                        rtRunThenableJob(v0, v1, v2);
                        break;
                    default:
                        fatal("internal: an unknown microtask kind in the queue");
                }
            },
            caught);
        if (threw) {
            Rooted<Value> thrown{caught};
            if (!rtReportUncaught(thrown.get())) {
                const std::string text = rtUncaughtText(thrown.get());
                std::fflush(stdout);
                std::fprintf(stderr, "%s in a microtask job\n", text.c_str());
                std::fflush(stderr);
            }
        }
        // Between jobs is the other "no ECMAScript code is running" point, so
        // a target a reaction handler deref'd stops being kept here rather than
        // at the end of the whole drain.
        rtClearKeptObjects();
    }
    reportParkedRejections();
}

void rtParkRejection(Value promise) {
    ensureQueueRoots();
    for (const Value& parked : g_parked) {
        if (parked.rawBits() == promise.rawBits()) return;
    }
    g_parked.push_back(promise);
}

void rtUnparkRejection(Value promise) {
    for (size_t i = 0; i < g_parked.size(); ++i) {
        if (g_parked[i].rawBits() == promise.rawBits()) {
            g_parked.erase(g_parked.begin() + static_cast<ptrdiff_t>(i));
            return;
        }
    }
}

void rtSetRejectionHook(RejectionHook hook) { g_rejectionHook = hook; }

namespace {
thread_local HostTaskPoster g_hostTaskPoster = nullptr;
}  // namespace

void rtSetHostTaskPoster(HostTaskPoster poster) { g_hostTaskPoster = poster; }

bool rtPostHostTask(Value job) { return g_hostTaskPoster != nullptr && g_hostTaskPoster(job); }

namespace {
thread_local JobContextHooks g_jobContext;
thread_local bool g_jobContextOn = false;
}  // namespace

void rtSetJobContextHooks(const JobContextHooks& hooks) {
    g_jobContext = hooks;
    g_jobContextOn = hooks.capture != nullptr && hooks.enter != nullptr && hooks.leave != nullptr;
}

const JobContextHooks* rtJobContextHooks() { return g_jobContextOn ? &g_jobContext : nullptr; }

void rtNotifyRejectionHandled(Value promise) {
    if (g_rejectionHook == nullptr) return;
    Rooted<Value> p{promise};
    const Value reason = rtPromiseResultOf(p.get());
    g_rejectionHook(1, p.get(), reason);
}

size_t rtMicrotaskQueueLength() { return g_queue.size(); }
size_t rtParkedRejectionCount() { return g_parked.size(); }

void rtAtCheckpoint(void (*fn)(void*), void* data) {
    for (const CheckpointCall& c : g_checkpoints) {
        if (c.fn == fn && c.data == data) return;
    }
    g_checkpoints.push_back({fn, data});
}

// Those asked for by these calls wait for the next checkpoint.
void rtRunCheckpointCalls() {
    if (g_checkpoints.empty()) return;
    std::vector<CheckpointCall> calls;
    calls.swap(g_checkpoints);
    for (const CheckpointCall& c : calls) c.fn(c.data);
}

bool rtCheckpointsPending() noexcept { return !g_checkpoints.empty(); }

}  // namespace bronze::runtime
