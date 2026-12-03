#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "runtime/compartment.h"
#include "runtime/host_globals.h"
#include "runtime/host_interrupt.h"
#include "runtime/interpreted_frames.h"
#include "runtime/value.h"
#include "embed/embed_handle.h"

// The host-facing embedding API: what a C++ application links to run a
// bronze-compiled program inside its own process — register globals, hand the
// program native functions and objects, call back into compiled code, and hold
// heap values across frames.
//
// This is NOT the generated-code ABI. bronze_abi.h stays pure C and lists only
// the symbols GENERATED code links against; nothing compiled code calls is
// declared here, and nothing here may ever move there. This header is C++ for
// a C++ host, and the boundary it sits on is host <-> runtime, not
// codegen <-> runtime.
//
// ---- THE THREADING CONTRACT ------------------------------------------------
//
// The runtime is PER-THREAD, and a thread needs no ceremony to get one. Every
// piece of mutable runtime state — heap, arena, the interning tables, the
// intrinsics, the microtask queue, the Persistent slots and finalizer
// registries below — is thread_local and built lazily on first touch, so a
// worker that simply calls in owns a fresh, fully independent runtime from
// that first call. There is no attach step, no init ordering between threads,
// and no cross-thread locking, because there is nothing shared to lock.
//
// What that buys, and what it imposes:
//
//  * A Value is THREAD-BOUND. It points into the heap of the thread that made
//    it, and so does everything reachable from it — a Persistent included,
//    which is a slot in its creating thread's registry. Handing either to
//    another thread is not a data race to synchronize away, it is nonsense:
//    the other thread's runtime has never heard of the value, and the
//    collector that owns it moves it without telling anyone else. Cross-thread
//    data travel is the HOST's job — serialize on one side, re-create on the
//    other.
//
//  * A compiled MODULE is NOT thread-bound: one image may run on any number
//    of threads at once. Everything it writes — inline caches, global cache,
//    template cells, environment cell, native import table — lives in a run
//    of its data that is per THREAD: the first thread to run the entry uses
//    the image's own bytes, every later thread's entry makes that thread a
//    copy of them as they were before anything wrote to them
//    (bronze_abi.h, bronze_module_instance), and compiled code reaches the
//    calling thread's copy through its TLS block. The shared remainder is
//    immutable once filled (the key remap holds process-wide interned ids).
//    The one rule: a thread runs the module's entry before it calls any of
//    the module's code — which it must anyway, since the entry is what makes
//    the functions a thread can reach. The values each thread's run
//    produces are that thread's, like every other Value.
//
//  * There is NO TEARDOWN. A thread's runtime lives until its thread exits and
//    its memory until process exit — deliberately leaked, because proving no
//    reference escaped would cost more than the memory does. Pool and reuse
//    worker threads rather than churning them.
//
// tests/threaded_modules is this contract in executable form: two compiled
// modules on two threads, concurrently, each against its own runtime — and
// one module image entered on two threads at once.
//
// THE GC CONTRACT, which every function below is written against: the heap is
// a moving generational collector, but a collection never moves or frees what
// the collecting thread's stack and registers name. Before every collection
// brass reads each word of the thread's stacks (and the callee-saved
// registers), pins in place every young object a word names, and, when it
// marks the old generation, marks every old one (brass docs/gc_contract.md
// 2.5). So a `Value` held in a plain C++ local is current, and its object
// alive, across any allocating call, and the order a call's arguments are
// evaluated in does not matter:
//
//     setElement(obj, 3, fromUtf8("x"));        // fine, either order
//
// A `Persistent` is for a value held where no stack names it: in heap memory
// (a member of a C++ object, a container, a static), across frames (between
// two calls from the host, in a callback registered for later). The scan is
// conservative: a stale word left in a dead frame can keep an object alive a
// little longer, so the moment a weak target is cleared or a finalizer runs
// is not exact (as JavaScript leaves it). Functions here that allocate say so.
//
// ---- THE TWO BOUNDARIES ----------------------------------------------------
//
// A host and a bronze runtime meet along two seams with very different rules,
// and confusing them is how a process ends up with two heaps.
//
//  1. The GENERATED-CODE ABI (src/abi/bronze_abi.h). Pure C, primitives only,
//     u64 in and u64 out. It is FINGERPRINT-CHECKED: every compiled object
//     carries the hash of the header it was built against, and the runtime
//     refuses to run a module whose stamp is not its own. That check is what
//     makes it safe to load a module built by a different bronze, on a
//     different day, with a different compiler — the check either passes or
//     names both versions and stops.
//
//  2. THIS header, the host↔runtime C++ boundary. It carries C++ types —
//     std::string, std::span, std::function, a class with a destructor — and
//     C++ has no stable ABI. There is NO fingerprint here and there cannot be
//     one, because the failures are not versioned facts about bronze: they are
//     facts about the two compilations. The host and the runtime must be built
//     BY THE SAME COMPILER, at the same major version, against the SAME C
//     RUNTIME (on MSVC: the same /MD or /MT, the same debug/release CRT). A
//     std::string crossing between two CRTs is freed by an allocator that
//     never allocated it, and a Persistent destroyed against a different
//     runtime's slot registry frees a root that is not there.
//
// A host that cannot guarantee (2) has one supported option and it is a good
// one: use only (1) — dlopen the module, resolve the four symbols
// bronze_abi.h documents, and drive it through the C ABI.
//
// BRONZE_EMBED_API is what makes (2) reachable across a shared runtime at all,
// and this header (with its companions embed_native.h, embed_typed_array.h,
// embed_profiler.h and embed_clone.h) is THE ONE PLACE in
// bronze that may carry such an annotation. The C ABI's export list is generated from the registry
// (cmake/bronze_abi_exports.cmake) precisely so no runtime source ever grows
// one; the exception is here because this boundary has no registry to generate
// from — the declarations below ARE the list.
//
//   (neither defined)          the static path: expands to nothing, unchanged.
//   BRONZE_EMBED_SHARED_BUILD  building the shared runtime: export.
//   BRONZE_EMBED_SHARED        a host linking the shared runtime: import.
#if defined(BRONZE_EMBED_SHARED_BUILD)
#  if defined(_WIN32)
#    define BRONZE_EMBED_API __declspec(dllexport)
#  else
#    define BRONZE_EMBED_API __attribute__((visibility("default")))
#  endif
#elif defined(BRONZE_EMBED_SHARED) && defined(_WIN32)
#  define BRONZE_EMBED_API __declspec(dllimport)
#else
#  define BRONZE_EMBED_API
#endif

namespace bronze {
class Realm;
// runtime/typed_array.h owns the definition; this is the opaque redeclaration,
// so typedArrayInfo below can name the kind without pulling the heap headers
// into every host translation unit.
enum class ElementKind : uint32_t;
}  // namespace bronze

namespace bronze::embed {

using Value = bronze::Value;
using Realm = bronze::Realm;

// ---- program entry ---------------------------------------------------------

// What src/rt/rt.cpp's `main` does, minus `main`: stdio setup, then the
// compiled program. Split so a host that already configured its stdio (an
// engine with its own console handling) is not forced back through it.

// Binary stdout and crash dialogs routed to stderr — the setup a standalone
// bronze executable performs before anything can fail. Idempotent.
BRONZE_EMBED_API void setupIo();

// Run the compiled program: a GC root frame for the call, then
// `bronze_main()`. The host registers its globals and functions BEFORE this —
// the program's top level runs here, and a read of a host global it performs
// must find the value already registered.
BRONZE_EMBED_API void runMain();

// setupIo() then runMain(): the whole of the standalone `main`, for a host
// with no stdio opinions.
//
// runMain and runProgram are NOT in the shared runtime. They name `bronze_main`
// at link time, and a shared runtime's modules arrive at RUN time under
// whatever names --entry-symbol gave them, so the symbol could never be
// resolved in that library. runEntry below is the same sequence with the entry
// passed in — which is what a host that loaded its module has.
BRONZE_EMBED_API void runProgram();

// ---- loadable modules (embed_module.cpp) -----------------------------------
//
// runMain() names `bronze_main` at LINK time, which is precisely what a host
// that loads its modules cannot do: it has a function POINTER, resolved from a
// module it opened, and a process may hold several. The two below are the same
// sequence with the entry as an argument.

// This runtime's ABI fingerprint — the hash of the bronze_abi.h it was built
// against. A loader compares it against the module's own `<entry>_abi_fingerprint`
// (bronze_abi.h documents that symbol) BEFORE calling the entry, and refuses
// the module naming both values when they differ. The comparison must read
// this at RUN time rather than compile the constant into the host: a host that
// baked in its own build's value would be checking the module against itself
// and would sail straight into the drift the stamp exists to catch.
BRONZE_EMBED_API uint32_t abiFingerprint();

// A compiled module's entry: `void(void)`, the shape `--entry-symbol` names.
using ModuleEntry = void (*)();

// Run one module's top level: a GC root frame for the call, then `entry()`,
// then the microtask checkpoint — exactly what runMain() does for the linked
// `bronze_main`. The host registers its globals BEFORE this, and checks the
// module's fingerprint before this, for the reasons both are stated above.
//
// Called once per module, in the host's chosen order. Everything a module
// needs at run time it registers itself at entry (the key remap, its own root
// spans), so ordering is the host's to decide and nothing here is per-process
// setup in disguise.
BRONZE_EMBED_API void runEntry(ModuleEntry entry);

// Install (or, with nullptr, remove) the calling thread's C++ -> JS entry hook
// (runtime/fn.h rtSetEnterJsHook): the tiered engine uses it to route calls
// into functions it is still interpreting. It lives on this surface because the
// hook is runtime state, and the compiler backend that installs it must reach
// the ONE runtime in the process — the shared image's, in a host that loads
// modules — rather than link a static copy of its own.
// `code` is bronze_abi.h's bronze_fn_code, spelled out so this header does not
// pull in the whole ABI registry.
using EnterJsHook = bool (*)(uint64_t (*code)(uint64_t, uint64_t, uint32_t, const uint64_t*),
                             uint64_t env_bits, uint64_t this_bits, uint32_t argc,
                             const uint64_t* argv, uint64_t* out_result);
BRONZE_EMBED_API void setEnterJsHook(EnterJsHook hook);

// Install (or, with nullptr, remove) the process's interpreted-frame walker
// (runtime/interpreted_frames.h): how a stack trace sees the JS frames the
// tiered engine is interpreting, which have no native code to find. On this
// surface for the reason setEnterJsHook is: it must reach the ONE runtime.
BRONZE_EMBED_API void setInterpretedFrameWalker(runtime::InterpretedFrameWalker walker);

// Install (or, with nullptr, remove) the calling thread's promise-rejection
// hook: HostPromiseRejectionTracker as an embedder with an event loop wants it
// (HTML "notify about rejected promises").
//
//  * Unhandled — at the end of every microtask drain, once per promise that
//    was rejected with no handler and still has none, in rejection order.
//    With a hook installed this REPLACES the stderr "Unhandled promise
//    rejection" line; with none, bronze prints it as before.
//  * Handled — a promise the hook was told about as Unhandled has just been
//    given its first handler (a `then`, `catch` or `await`). Called
//    synchronously from inside that subscription, so it runs in the middle of
//    user code: record it and act later (HTML queues a task), never call back
//    into JS from here.
//
// `promise` and `reason` are raw Values, current for the hook's call: a hook
// that keeps them past it puts them in Persistents.
enum class PromiseRejectionOperation : uint32_t { Unhandled = 0, Handled = 1 };
using PromiseRejectionHook = void (*)(PromiseRejectionOperation op, Value promise, Value reason);
BRONZE_EMBED_API void setPromiseRejectionHook(PromiseRejectionHook hook);

// Install (all three) or remove (any null) the calling thread's job-context
// hooks: for an embedder that runs realms of its own on one global object
// (bro's iframes), so a promise job runs in the realm that subscribed it, as
// NewPromiseReactionJob's realm would be in a runtime with one global per
// realm. `capture` names the context current at a `then`, an `await` or a
// thenable's adoption (0: none, the job runs wherever the checkpoint does;
// below 2^53); the job's call is wrapped in `enter` / `leave` of it, leave
// also when it throws. Both run inside the microtask checkpoint and may
// allocate and call into JS. With none installed a subscription costs one
// branch more.
using JobContextCapture = uint64_t (*)();
using JobContextSwitch = void (*)(uint64_t context);
BRONZE_EMBED_API void setJobContextHooks(JobContextCapture capture, JobContextSwitch enter,
                                         JobContextSwitch leave);

// Install (or, with an empty function, remove) the calling thread's TASK
// queue. bronze has no event loop: the jobs HTML makes tasks rather than
// microtasks — a MessagePort's message — go to `post`, which queues the task
// it is handed on the host's loop and runs it once, after the microtask
// checkpoint. The task holds what it runs in a Persistent, so the host may
// keep it across collections. With none installed, those jobs run as
// microtasks.
BRONZE_EMBED_API void setHostTaskPoster(std::function<void(std::function<void()>)> post);

// ---- module unload / hot swap ----------------------------------------------
//
// A module's entry registers the module's own root spans (its global cache,
// its module-environment cell, its function-singleton slots) with the
// collector. The pair below is how a host takes them back out, which is the
// runtime's whole share of hot swap:
//
//     ModuleHandle h = beginModuleLoad();
//     runEntry(entry);            // spans registered here carry the handle
//     endModuleLoad(h);           // spans registered from here on are nobody's
//     ...
//     unloadModule(h);            // the spans stop being roots
//
// beginModuleLoad is called immediately BEFORE the entry it brackets and
// nothing else runs a module entry in between: the bracket is what ties the
// registrations to the handle. A host that never brackets (or a linked
// program) gets permanent registrations, exactly as before.
//
// endModuleLoad CLOSES the bracket. Without it the handle stays current, and
// every span registered on the thread afterwards — by a program the host
// compiles and runs later, by a module whose first read of a provided global
// happens in a callback — would carry this module's handle and die with it.
// That is wrong in both directions: a later program is not this module, and
// unloading this module must not unroot it. After endModuleLoad such spans
// are epoch 0, permanent, which is the safe error: a stale cache cell keeps a
// global alive, a dropped one keeps a running program's cells untraced.
// Ending a handle that is not current is a no-op, so a host may end
// unconditionally.
//
// WHAT UNLOAD MEANS — AND WHAT IT DOES NOT:
//
//  * The module's .data stops being a ROOT SOURCE. Heap values the module
//    created live exactly as long as something else references them: a host
//    Persistent, another module, a property on globalThis. Nothing is freed
//    eagerly; the next collection simply stops tracing through the module's
//    own tables. In particular, functions the module assigned onto globalThis
//    are still referenced BY globalThis — the new version overwriting those
//    names is what actually lets the old module's environment die.
//
//  * THE HOST MUST NEVER FreeLibrary/dlclose THE IMAGE. Function objects and
//    closures hold raw code pointers into the module's .text, and proving no
//    such reference survives would be a whole-heap analysis. The image is
//    deliberately leaked — a few MB per swap is the price of soundness, and a
//    dev-loop host swaps a bounded number of times per run. Load the NEW
//    version from a distinct path (or copy) so the loader maps a fresh image
//    rather than handing back the old one.
//
//  * Interned property keys and hidden-class shapes the module minted are
//    immortal by design and are not reclaimed.
//
// Calling unloadModule while a call into the module's code is on the stack is
// a host error, exactly as freeing any object mid-use is.
using ModuleHandle = uint64_t;
BRONZE_EMBED_API ModuleHandle beginModuleLoad();
BRONZE_EMBED_API void endModuleLoad(ModuleHandle module);
BRONZE_EMBED_API void unloadModule(ModuleHandle module);

// Forget the current realm's module registry (runtime/module_registry.h): the
// module namespaces earlier units published so later units bind them. A host
// reloading its page in the same realm calls this alongside unloadModule, so
// the reloaded page compiles and evaluates its modules afresh rather than
// binding the previous page's instances.
BRONZE_EMBED_API void clearModuleRegistry();
BRONZE_EMBED_API bool invalidateModuleRegistryEntry(const std::string& path);
BRONZE_EMBED_API bool lookupModuleRegistryEntry(const std::string& path, Value& out);

// Collect now. A host that has just released a large graph — a level torn
// down, a frame's scratch objects dropped — knows something the heap's own
// growth heuristic does not, and this is how it says so. Everything the host
// holds in a Persistent survives and is updated in place; every raw pointer
// the host obtained from typedArrayInfo or arrayBufferInfo is DEAD after this,
// by the pointer contract those functions carry.
BRONZE_EMBED_API void collectGarbage();

// Gone idle: a minor collection, then the young generation's unused pages
// handed back to the system (the eden, all of it after the collection, and
// the survivor space above its live objects). Returns the bytes released.
// The same contract as collectGarbage: Persistents survive, raw pointers die.
BRONZE_EMBED_API size_t releaseIdleHeapMemory();

// A minor collection now: the young generation only. For a host that knows a
// pause costs nothing at this moment (between frames) and collects ahead of
// the heap's own trigger, which would otherwise run it at whichever
// allocation found eden full. The same contract as collectGarbage.
BRONZE_EMBED_API void collectYoungGarbage();

// Host memory a JS object keeps alive that the heap cannot see: a handle's
// pixels, a decoded image's texture. A handle is a few words of heap however
// much it holds, so a program that makes them and drops them allocates too
// little for the heap's own trigger, and the memory behind the dead ones
// waits for a collection that may not come before the process runs out.
// Reported here (bytes more, or fewer as a negative delta, when it is freed:
// every addition matched by its removal, on the thread that added it), it
// counts with the thread's external ArrayBuffer blocks: once the bytes the
// thread added since its last request pass the larger of 64 MB and what it
// had live before them, a full collection of its heap is requested, run by
// its next allocation.
BRONZE_EMBED_API void adjustExternalMemory(int64_t delta);

// How near the heap is to collecting on its own (brass::gc::Heap::pressure):
// a minor collection when edenUsed reaches edenCapacity (eden's adaptive
// limit, which shrinks while much of each eden survives), a full one when
// oldGrowth passes fullThreshold. And where an incremental collection
// (embed_gc.h) is: a cycle open (marking), or the last one's sweep still to
// do (sweeping, with unsweptBlocks mature blocks of it left, about a
// microsecond each).
struct HeapPressure {
    size_t edenUsed{0};
    size_t edenCapacity{0};
    uint64_t oldGrowth{0};
    uint64_t fullThreshold{0};
    bool marking{false};
    bool sweeping{false};
    size_t unsweptBlocks{0};
};
BRONZE_EMBED_API HeapPressure heapPressure();

// Gone idle, the compiler's half: the MIR bodies of every program's
// functions whose code exists (bytecode or native) are dropped. A body is
// built again from the program's lowered IL, the same as before, when a
// tier-up, an OSR entry or a deopt next reads it. Returns the bytes
// released; 0 while a compile is reading the program. Any thread.
BRONZE_EMBED_API size_t releaseIdleCompiledBodies();
// The same, stopping once about `budgetBytes` are released; *finished is
// false when bodies were left, and the next call goes on from there. For a
// host releasing on frames, a slice a frame.
BRONZE_EMBED_API size_t releaseIdleCompiledBodies(size_t budgetBytes, bool* finished);

// The collector's relocation counter: advanced by every collection that moves
// an object, so it changes when addresses change and not merely when
// collections complete. This
// is the primitive an identity map is built on — a host table keyed on raw
// value bits (toBits) records this number when it builds its index and
// rebuilds when the number has moved on, and such a cache cannot go stale,
// because bits only change when this does. The bronze Map keyed on objects
// uses the same discipline internally (heap.h relocation_epoch).
BRONZE_EMBED_API uint64_t relocationEpoch();

// Creates the calling thread's heap if it has none. The heap is brass's
// collector (brass::gc::Heap), and creating it binds it as the thread's
// current brass heap, so every brass interpreter built on the thread from
// then on registers its frames with it. Anything that touches the runtime
// does this implicitly; the compiler backend calls it before it builds an
// interpreter. On this surface for the reason setEnterJsHook is: it must reach
// the ONE runtime.
BRONZE_EMBED_API void bindThreadHeap();

// ---- callee naming bridge & profile report (embed_module.cpp) --------------
using ProfileCalleeNamer = bool (*)(uint64_t calleeBits, void* code, char* out, size_t outSize);
BRONZE_EMBED_API void setProfileCalleeNamer(ProfileCalleeNamer namer);
BRONZE_EMBED_API void dumpProfileReport();

// ---- inline-cache harvest (embed_module.cpp; docs/type-feedback.md) --------
// Harvest the module whose IC identity record is `identity` (an image's
// `<entry>_ic_identity`, eval::LoadedModule::icIdentity) into `path`: from
// then on its instances are read back as a type-feedback file a later build
// takes with --feedback-in (eval::EvalOptions::feedbackInPath). An empty path
// stops it. False for a module built with a profile (never harvested) or a
// record this runtime does not read. eval::runModule calls it for
// EvalOptions::harvestOutPath.
BRONZE_EMBED_API bool harvestInlineCaches(const void* identity, const std::string& path);
// Reads this thread's live instances of every harvested module and writes
// their files now; the number written. Call it from the thread that runs the
// module, while its realm is alive: before a host exits through `_exit`, when
// a page is hidden, before a reload (a reload's reset also keeps what the
// caches held, so calling it once at the end is enough when the process
// exits normally). Nothing to do costs one load.
BRONZE_EMBED_API int writeInlineCacheHarvests();

// ---- runtime telemetry (embed_module.cpp) ----------------------------------
struct RuntimeTelemetry {
    size_t heapUsedBytes{0};
    size_t heapCommittedBytes{0};
    size_t heapReservedBytes{0};
    uint64_t gcCollections{0};
    uint64_t gcPauseNs{0};
    uint64_t shapeTransitions{0};
    // Full collections, of all generations. A host that waits for garbage to
    // be proven unreachable rather than forcing a collection of its own
    // watches this advance: after it does, a WeakRef to an old object that
    // nothing reached when that collection started reads back undefined. A
    // marking cycle (embed_gc.h) counts at its finish but decides what was
    // unreachable at its start: while heapPressure().marking, wait for the
    // count to pass the next one.
    uint64_t gcFullCollections{0};
};
BRONZE_EMBED_API RuntimeTelemetry getRuntimeTelemetry();

// Every program's MIR function bodies: built (first builds and builds again),
// released (releaseIdleCompiledBodies), and the bytes those held now keep. It
// walks every function, so it is for a memory report, not a frame loop.
struct CompiledBodyStats {
    uint64_t built{0};
    uint64_t released{0};
    size_t liveBytes{0};
};
BRONZE_EMBED_API CompiledBodyStats getCompiledBodyStats();

// ---- the microtask checkpoint (embed_run.cpp) ------------------------------
//
// Promise reactions and async resumptions run as JOBS, and a job runs only
// when something drains the queue. `runMain` drains once after the program's
// top level, which is all a batch program needs; a host with a FRAME LOOP owns
// the rest. The pair below is what it pumps with — typically
// `drainMicrotasks()` once per frame, after the frame's calls into compiled
// code and before presenting.
//
// Draining RUNS USER CODE and ALLOCATES: a Value the host holds in a local
// stays current across it, one it keeps in heap memory lives in a Persistent
// (the GC contract above). It is safe to call with an empty queue, and
// safe to call from a stack with no bronze frame on it.
BRONZE_EMBED_API void drainMicrotasks();

// Is there anything queued? For a host that wants to know whether a frame's
// work actually finished — and for a shutdown path that drains to quiescence
// before tearing the runtime down. Never necessary before drainMicrotasks(),
// which is a no-op on an empty queue.
BRONZE_EMBED_API bool microtasksPending();

// 9.13 ClearKeptObjects on its own, for a host at a point where no
// ECMAScript code is running that is not the microtask checkpoint: a host
// that makes and reads WeakRefs of its own between frames (`new WeakRef` and
// `deref` both keep their target for the rest of the job) releases them here,
// so its own reads never hold a target through the next frame's collections.
// drainMicrotasks already does this; it is the rest of the checkpoint a host
// may not want.
BRONZE_EMBED_API void clearKeptObjects();

// ---- host globals ----------------------------------------------------------

// Provide `name` as a global of the compiled program. The compile side is
// `--host-globals`: a name must be in the manifest the program was compiled
// with for its reads to reach the registry at all. Registering again replaces
// the value. The value is rooted for the life of the process.
BRONZE_EMBED_API void registerGlobal(std::string_view name, Value value);

// What a page's write to a host global does — WebIDL's attributes on the
// Window. `Replaceable` (registerGlobal's): the write makes the name an
// ordinary own data property of the global object, and that realm reads it
// from the global object from then on. `Readonly` (`document`, `history`,
// `window`, `navigator`): the global object's property is non-writable and
// non-configurable, so the write is a no-op in sloppy code and a TypeError in
// strict code, `delete` and `defineProperty` are refused, and the registry
// keeps answering. A page's `Object.defineProperty` of a Replaceable name
// overrides it. Host globals are enumerable properties of the global object.
enum class GlobalKind : uint8_t { Replaceable, Readonly };
BRONZE_EMBED_API void registerGlobal(std::string_view name, Value value, GlobalKind kind);

// A host global that is an accessor (`location`, `name`, `status`, the `on*`
// handlers): reads — bare or `window.x` — call `getter` with the global
// object as `this`, and writes call `setter` with the value. `setter`
// undefined makes it read-only. Never cached. The getter and setter are
// function values made in the realm (createFunction); they are rooted by the
// global object's property. `configurable` false makes it [LegacyUnforgeable]
// (`location`): a page can neither delete nor redefine it; registering it
// again rewrites its getter and setter.
BRONZE_EMBED_API void registerGlobalAccessor(std::string_view name, Value getter, Value setter,
                                             bool configurable = true);

// Provide `name` now and its value later: the registry lists it at once (the
// manifest, hasHostGlobal and `typeof name` see it), and the first read of it
// (compiled bare read, globalValue, `globalThis.name`) runs `init` on this
// thread, which registers the real value with registerGlobal. Meant for a
// host's wrapper module that most programs never touch: its entry can wait
// in `init` until one does. Several names may share one init, which must
// then be idempotent; assigning `globalThis.name` while init runs (a module
// publishing what it built) registers the value. A module entry run from
// init does not drain the microtask queue: those jobs belong to the program
// mid-run. A name init leaves unregistered reads as undefined. Registering
// a name that already has a value does nothing.
BRONZE_EMBED_API void registerLazyGlobal(std::string_view name, std::function<void()> init);
// Run a pending lazy global's init now (a host path that needs what it
// builds without reading the name). A no-op once forced.
BRONZE_EMBED_API void forceLazyGlobal(std::string_view name);
// Run `init` the way a lazy global's init runs (module entries inside it do
// not drain the microtask queue): for a host that defers a module behind
// something other than a global name, such as a namespace accessor.
BRONZE_EMBED_API void runAsLazyInit(const std::function<void()>& init);

// Is `name` in the host-global registry? Pending lazy names count; asking
// does not force one. The load-time half of a manifest
// check: a module's `<entry>_host_globals` manifest names every global the
// program was compiled to expect from its host, and a manifest name nobody
// registered is a fatal at first READ, mid-run. A loader that walks the
// manifest and probes here can refuse the module at load time with a message
// naming the gap instead.
BRONZE_EMBED_API bool hasHostGlobal(std::string_view name);

// Every name in the host-global registry, in registration order, with a
// replaced name keeping its first position. This is the compile side of
// `--host-globals` read back off the run-time side: a host that has finished
// registering can hand the result to `EvalOptions::hostGlobals`, or print it
// as a manifest for an ahead-of-time `bronze build`, and the two lists cannot
// drift because there is only one. Per-thread like the registry itself (the
// threading contract above): a worker asking on its own thread sees what that
// thread registered. Does not allocate on the JS heap.
BRONZE_EMBED_API std::vector<std::string> hostGlobalNames();

// The value a free read of `name` in compiled code would see: the builtin
// ladder first (Math, the constructors — a host cannot shadow those, exactly
// as the compiled path cannot), then the host-global registry, then own
// properties of globalThis (a program that assigned `globalThis.foo = ...`
// created the global its next free `foo` reads). `found` is false where a
// compiled read would fatal — the probe-and-degrade answer a host binding
// wants. MAY ALLOCATE (the builtin namespaces build lazily), so the usual
// Persistent rules apply to the result.
struct GlobalValue {
    Value value;  // undefined when !found
    bool found{false};
};
BRONZE_EMBED_API GlobalValue globalValue(std::string_view name);

// ---- host natives: embed_native.h ------------------------------------------
//
// Binding C functions under JS paths the compiler calls directly
// (registerNative and the registry around it) is its own header, included at
// the end of this one.

// ---- CreateDynamicFunction, answered by the host ---------------------------
//
// `new Function(src)`, and the generator/async/async-generator forms, refuse by
// name in a standalone bronze program: compiling a string at run time is the
// one thing an ahead-of-time compiler cannot do. A host that ALREADY runs an
// interpreter is a different situation — bro embeds QuickJS beside the compiled
// code — and this is how it says so. Install a hook and the four constructors
// ask it; install nothing and the refusal is unchanged, which is the default
// and the right answer for every host that has no interpreter to offer.
//
// What bronze does with the result: nothing but return it. The hook is handed
// 27.3.1.1's raw arguments (parameter lists then body, unconverted — ToString
// is the host's, so it can refuse a bad argument in its own words) and gives
// back a callable. bronze never parses the source and never inspects what came
// back, so the function may be a bronze function object the host built, or a
// wrapper around something living entirely in the host's own engine.
//
// `args` points at ROOTED slots the collector updates in place, so the span
// stays current across anything the hook allocates. Throwing works the way it
// does from a NativeFn: call a throw helper and return its result.
using DynamicFunctionKind = runtime::DynamicFunctionKind;
using DynamicFunctionHook = runtime::DynamicFunctionHost;
BRONZE_EMBED_API void setDynamicFunctionHook(DynamicFunctionHook hook);

// ---- eval, answered by the host ---------------------------------------------
//
// `Function`'s sibling seam. `eval` is a real provided global — `typeof eval`
// is "function", `const e = eval` is a value, and both the direct and the
// indirect spelling call the same object — whose body hands SOURCE TEXT to
// this hook, or throws a catchable TypeError when none is installed. The
// runtime performs 19.2.1 step 2 itself, so the hook only ever sees a string
// value; what comes back is returned to the program uninspected.
//
// The one thing the hook is NOT given is the caller's scope: an AOT frame has
// no environment record to reify, so both spellings carry the indirect
// (global-environment) semantics, and the lowering warns at syntactically
// direct call sites. `source` is a ROOTED slot, current across anything the
// hook allocates; throwing works the way it does from a NativeFn.
using DynamicEvalHook = runtime::DynamicEvalHost;
BRONZE_EMBED_API void setDynamicEvalHook(DynamicEvalHook hook);

// ---- import(), answered by the host -----------------------------------------
//
// The third seam. bronze follows every `import()` it can read at compile time
// — a string literal, or a template literal with a static head and a tail
// ending in a module extension, which it globs — and those calls resolve to
// compiled namespaces without ever reaching the runtime. A specifier it could
// not read (a variable; `../../${path}`) is warned about at compile time and
// arrives here at run time, where a standalone program rejects it with a
// TypeError. A host that can load modules itself installs a hook and is
// handed the specifier value (a ROOTED slot, unconverted) and the importing
// module's URL — its `import.meta.url` text, the base a relative specifier is
// resolved against. The hook's answer is returned uninspected; the program is
// awaiting it, so return a promise. Throwing works the way it does from a
// NativeFn.
using DynamicImportHook = runtime::DynamicImportHost;
BRONZE_EMBED_API void setDynamicImportHook(DynamicImportHook hook);

// ---- native functions (embed_function.cpp) ---------------------------------

// A host callable, invoked when compiled JS calls the wrapping function
// object. Arguments up to `kFastInlineArgs` are copied into the trampoline's
// native stack frame and kept current across allocating calls by the
// collector's conservative stack scan (`fastHostTrampoline`); calls with more
// arguments take the rooted path (`fastHostTrampolineWide`). `thisValue` is a
// plain copy, current as a local as with any other Value.
//
// No ShadowStackFrame is opened automatically for the callback. Everything on
// the embed surface opens its own where needed; any callback that reaches past
// embed into bronze::runtime::Rooted<> directly must open a ShadowStackFrame first.
//
// To throw into JS, call one of the throw helpers below. Their exception, plus
// std::bad_alloc / std::exception (converted to JS out-of-memory / Error),
// unwind cleanly to JS `catch`.
using NativeFn = std::function<Value(Value thisValue, std::span<const Value> args)>;
using FastNativeFn = Value (*)(void* data, Value thisValue, std::span<const Value> args);

inline constexpr uint32_t kFastInlineArgs = 16;

// Wrap `fn` (+ `data`) or `NativeFn` into a bronze function object callable from
// compiled JS. `arity` is the count short calls are padded to (undefined fill)
// and sets `.length`. `name` empty leaves the function unnamed, as native builtins
// default to; passing a name sets `.name` and populates profiler reports. ALLOCATES.
BRONZE_EMBED_API Value makeFunction(FastNativeFn fn, void* data, HandleDestructor dataDtor,
                                    uint32_t arity, std::string_view name = {});
BRONZE_EMBED_API Value makeFunction(NativeFn fn, uint32_t arity = 0);
BRONZE_EMBED_API Value makeFunction(NativeFn fn, uint32_t arity, std::string_view name);

// Direct env-free native function matching bronze's internal calling ABI.
// Allocates no FastHost/env handle and leaves BRONZE_ABI_FN_FLAG_NEEDS_ENV
// clear so method-call ICs, prototype accessor stubs, and Tier-2 member
// speculation invoke `code` directly from generated machine code.
using DirectNativeFn = uint64_t (*)(uint64_t envBits, uint64_t thisBits,
                                    uint32_t argc, const uint64_t* argv);

BRONZE_EMBED_API Value makeDirectFunction(DirectNativeFn code,
                                          uint32_t jsLength = 0,
                                          std::string_view name = {});

// Raise JS out-of-memory error. Safe to call OUTSIDE a catch block after
// catching std::bad_alloc inside a direct host thunk.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4646)
#endif
[[noreturn]] BRONZE_EMBED_API void throwOutOfMemory();
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// Callable `Value(Value thisValue, std::span<const Value> args)` overload
// avoiding std::function heap boxing and double indirection (captureless
// lambdas carry zero boxed state). ALLOCATES.
template <typename F>
    requires (!std::is_same_v<std::decay_t<F>, NativeFn> &&
              std::is_invocable_r_v<Value, std::decay_t<F>&, Value, std::span<const Value>>)
Value makeFunction(F&& f, uint32_t arity = 0, std::string_view name = {}) {
    using Fn = std::decay_t<F>;
    if constexpr (std::is_empty_v<Fn> && std::is_default_constructible_v<Fn>) {
        (void)f;
        return makeFunction(
            [](void*, Value self, std::span<const Value> args) -> Value {
                Fn fn{};
                return fn(self, args);
            },
            nullptr, nullptr, arity, name);
    } else {
        auto* boxed = new Fn(std::forward<F>(f));
        return makeFunction(
            [](void* d, Value self, std::span<const Value> args) -> Value {
                return (*static_cast<Fn*>(d))(self, args);
            },
            boxed, [](void* d) { delete static_cast<Fn*>(d); }, arity, name);
    }
}

// Raise into the compiled program, exactly as the builtins in
// src/runtime/builtin_*.cpp do: each throws the runtime's one exception type
// (brass::runtime::BrassException carrying the thrown value) and never
// returns. The Value return type lets a callback spell `return throwX(...)`.
// The raise unwinds the callback's own C++ frames, so hold resources in RAII.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4646)  // noreturn with a non-void type, on purpose
#endif
[[noreturn]] BRONZE_EMBED_API Value throwValue(Value thrown);
[[noreturn]] BRONZE_EMBED_API Value throwError(const std::string& message);
[[noreturn]] BRONZE_EMBED_API Value throwTypeError(const std::string& message);
[[noreturn]] BRONZE_EMBED_API Value throwRangeError(const std::string& message);
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// ---- object building (embed_object.cpp) ------------------------------------

BRONZE_EMBED_API Value createObject();

// Allocate a fresh JavaScript Array (`[]`), inheriting Array.prototype. ALLOCATES.
BRONZE_EMBED_API Value makeArray(uint32_t length = 0);

// Define an own data property (enumerable, like an assignment). The receiver
// may be a plain object or a FUNCTION: `URL.createObjectURL` is a property on
// a function value, and a host shipping such a namespace has to be able to
// spell it. On a function the definition lands where a class `static` member's
// would; `name`, `length` and `prototype` are slot-backed or non-writable
// (10.2.9, 10.2.10, 10.2.4) and are refused by name, loudly — hard errors
// over a property the reads would then lie about. ALLOCATES; returns `obj`.
BRONZE_EMBED_API Value setProperty(Value obj, std::string_view key, Value v);

// The three attributes of a data property (ECMA-262 6.1.7.1). The default is
// an assignment's: writable, enumerable, configurable.
struct PropertyAttributes {
    bool writable = true;
    bool enumerable = true;
    bool configurable = true;
};

// A WebIDL constant's (WebIDL 3.7.3, "Constants"): read-only, enumerable and
// permanent, on the interface object and its prototype alike. A program's
// assignment to one is discarded (a TypeError in strict code), and a read of
// one through the prototype chain is cached as its value (bronze_abi_layout.h,
// "the CONSTANT entry").
inline constexpr PropertyAttributes kConstantAttributes{false, true, false};

// setProperty with the attributes spelled: the same receivers, the same
// refusals. The attributes apply to a NEW property; asking for anything but
// the default over an own property that already exists is a hard error (the
// redefinition is not what this makes). ALLOCATES; returns `obj`.
BRONZE_EMBED_API Value defineProperty(Value obj, std::string_view key, Value v, PropertyAttributes attrs);

// Delete an own property from `obj`. Returns true if deletion succeeded or property was absent.
BRONZE_EMBED_API bool deleteProperty(Value obj, std::string_view key);

// `obj[3] = v` spelled from the host, for any receiver the program could
// write through: an Array grows and renumbers, a typed array converts and
// stores (or drops the write, out of range, exactly as JS does), a plain
// object takes the canonical numeric string, which is what enumeration order
// keys off.
//
// The two halves have different SEMANTICS and that is deliberate. A plain
// object is DEFINED onto, like setProperty and for the same reason: a host
// building an object must not run an inherited setter. Everything else goes
// through the generic element-set path a compiled `arr[i] = v` takes, because
// an array's length bookkeeping and a typed array's narrowing conversion are
// that path's, and reimplementing either here would be a second, drifting
// answer to a question the runtime already answers.
//
// A throw from that path (a frozen array, a detached buffer) is handled the
// way getProperty handles a throwing getter: the throw is caught at the host
// boundary and the write is dropped. ALLOCATES; same return contract
// as setProperty.
BRONZE_EMBED_API Value setElement(Value obj, uint32_t index, Value v);

// `get key()` / `set key(v)` as one accessor property; pass undefined for a
// half the host does not provide. ALLOCATES; same return contract.
BRONZE_EMBED_API Value defineAccessor(Value obj, std::string_view key, Value getter, Value setter,
                     bool enumerable = true);

// Object.freeze, for a host handing the program a namespace it must not be
// able to redecorate. Returns the object (freezing does not move it, but the
// uniform shape keeps call sites chainable).
BRONZE_EMBED_API Value freeze(Value obj);

// ---- property reads (embed.cpp) --------------------------------------------

// `obj[key]` through the same generic element-get path a computed read in
// compiled code takes — prototype chain, accessors and all. A getter that
// throws is handled the way `call` handles a throw: it is caught at the host
// boundary and the read answers undefined (a host
// accessor has no JS frame to propagate into). MAY ALLOCATE and MAY RUN USER
// CODE (a getter); the host's local Values stay current across it (the GC
// contract above).
BRONZE_EMBED_API Value getProperty(Value obj, std::string_view key);

// `obj[3]` spelled from the host — the numeric key takes the same path a
// program's `arr[i]` does, so it answers for real arrays, typed arrays and
// plain objects alike. Same allocation and throw contract as getProperty.
BRONZE_EMBED_API Value getElement(Value obj, uint32_t index);

// ---- realms (embed_realm.cpp) -----------------------------------------------

// A Realm encapsulates its own global object (globalThis), builtins, and
// environment. Entering a realm pushes it onto the thread's active realm stack;
// all subsequent accesses to globalThis and global variable lookups delegate to
// the active realm's global object. Exiting a realm pops it from the stack.
// ALLOCATES (the global object).
BRONZE_EMBED_API Realm* createRealm(Value customGlobal = Value::fromUndefined());
BRONZE_EMBED_API void destroyRealm(Realm* realm);
BRONZE_EMBED_API void enterRealm(Realm* realm);
BRONZE_EMBED_API void exitRealm();
BRONZE_EMBED_API Value getRealmGlobal(Realm* realm = nullptr);
BRONZE_EMBED_API Realm* currentRealm();

// Ownership groups. A native handle unwraps only in a realm of the group of
// the realm that made it (rtHandleData); a realm starts in a group of its
// own. joinRealmGroup puts `realm` in `member`'s group: a host's frames of one
// app, which reach each other's documents as the web's same-origin frames do,
// while another app's realm stays apart. Join before the realm makes
// anything.
BRONZE_EMBED_API void joinRealmGroup(Realm* realm, Realm* member);
BRONZE_EMBED_API bool sameRealmGroup(const Realm* a, const Realm* b);

// Run `hook` whenever a realm is about to be destroyed, before its global and
// host globals go: a host keeping per-realm state (its classes' prototypes,
// keyed by realm) drops that realm's share so it is collectable and a later
// realm at the same address starts clean. Process-wide, deduplicated, run on
// the destroying thread; register once at startup.
using RealmDestroyHook = void (*)(Realm* realm);
BRONZE_EMBED_API void addRealmDestroyHook(RealmDestroyHook hook);

// RAII helper for entering and exiting a realm.
class RealmScope {
public:
    explicit RealmScope(Realm* realm) : realm_(realm) {
        enterRealm(realm_);
    }
    ~RealmScope() {
        exitRealm();
    }
    RealmScope(const RealmScope&) = delete;
    RealmScope& operator=(const RealmScope&) = delete;

private:
    Realm* realm_;
};

// ---- compartments (embed_compartment.cpp; runtime/compartment.h) ------------
//
// A realm whose entries run on a fiber of its own in time slices, for a host
// running several apps on one thread. Every entry into the app (an event, a
// timer, a frame callback, a module's evaluation) is a job handed to
// runInCompartment: it runs on the compartment's fiber in its realm, then the
// fiber's own microtask queue is drained. A job that spends its slice yields
// at the next loop backedge or function entry (Yielded), and the host resumes
// it on a later turn. terminateCompartment ends it with nothing the app can
// catch, unwinding a suspended job; a dead compartment refuses every job.
using Compartment = runtime::Compartment;
using CompartmentOptions = runtime::CompartmentOptions;
using CompartmentState = runtime::CompartmentState;
using CompartmentStatus = runtime::CompartmentStatus;
using CompartmentJob = runtime::CompartmentJob;

BRONZE_EMBED_API Compartment* createCompartment(Realm* realm, const CompartmentOptions& options = {});
BRONZE_EMBED_API void destroyCompartment(Compartment* c);
BRONZE_EMBED_API CompartmentStatus runInCompartment(Compartment* c, CompartmentJob job, void* arg);
// The same, for a callable (a lambda): it is called inside the job.
inline CompartmentStatus runInCompartment(Compartment* c, const std::function<void()>& fn) {
    return runInCompartment(
        c, [](void* arg) { (*static_cast<const std::function<void()>*>(arg))(); },
        const_cast<std::function<void()>*>(&fn));
}
BRONZE_EMBED_API CompartmentStatus resumeCompartment(Compartment* c);
BRONZE_EMBED_API void terminateCompartment(Compartment* c, const std::string& reason);
BRONZE_EMBED_API void requestCompartmentTerminate(Compartment* c, const std::string& reason);
BRONZE_EMBED_API CompartmentState compartmentState(const Compartment* c);
BRONZE_EMBED_API Realm* compartmentRealm(const Compartment* c);
// The compartment whose job is running on this thread, or null.
BRONZE_EMBED_API Compartment* runningCompartment();
BRONZE_EMBED_API uint32_t compartmentOverruns(const Compartment* c);
BRONZE_EMBED_API double compartmentLongestOverrunMs(const Compartment* c);
BRONZE_EMBED_API std::string compartmentLongestOverrunSite(const Compartment* c);

// Per-thread callback invoked from Atomics.notify when an async waiter
// registered on this thread wakes, plus earliest finite waitAsync deadline.
BRONZE_EMBED_API void setAtomicsWaitWakeCallback(void (*fn)(void* arg), void* arg);
BRONZE_EMBED_API double nextAsyncAtomicsTimeoutMs();

// ---- host interrupts (embed_compartment.cpp; runtime/host_interrupt.h) -----
//
// A function the host has a thread run at its next interrupt poll (a loop
// backedge or function entry of generated code), between two steps of the
// script it is running: registered on that thread, requested from any. It
// must not run script, allocate on the runtime's heap or throw; it is skipped
// while the stack below the poll is short, and natives are not interrupted.
using HostInterrupt = runtime::HostInterrupt;
BRONZE_EMBED_API HostInterrupt* registerHostInterrupt(void (*fn)(void* arg), void* arg);
BRONZE_EMBED_API void unregisterHostInterrupt();
BRONZE_EMBED_API void requestHostInterrupt(HostInterrupt* h);

// Host code that calls into an app and cannot be re-entered by another
// app's turn before it returns holds one: a spent slice yields only after it.
BRONZE_EMBED_API void beginNoYield();
BRONZE_EMBED_API void endNoYield();
class NoYieldScope {
public:
    NoYieldScope() { beginNoYield(); }
    ~NoYieldScope() { endNoYield(); }
    NoYieldScope(const NoYieldScope&) = delete;
    NoYieldScope& operator=(const NoYieldScope&) = delete;
};

// The locale-sensitive builtin methods, answered by the host's Intl
// (runtime/locale_hooks.h): the builtin stays the same frozen function and
// calls `fn` with its receiver and arguments, under the NativeFn contract. A
// host never assigns these onto the prototypes, which lockdown freezes. Per
// thread; an empty `fn` restores bronze's own.
enum class LocaleMethod : uint8_t {
    NumberToLocaleString,
    DateToLocaleString,
    DateToLocaleDateString,
    DateToLocaleTimeString,
    StringLocaleCompare,
};
BRONZE_EMBED_API void setLocaleMethod(LocaleMethod which, NativeFn fn);

// ---- binary data: embed_typed_array.h --------------------------------------
//
// Typed-array and ArrayBuffer access, construction and external storage are
// their own header, included at the end of this one.

// ---- promises (embed_promise.cpp) ------------------------------------------

// A fresh pending intrinsic promise. ALLOCATES.
BRONZE_EMBED_API Value createPromise();

// Resolve/reject a promise with `value`/`reason`. Settling schedules reaction
// jobs into the microtask queue (the same queue drainMicrotasks() drains).
// First settle wins (the [[AlreadyResolved]] latch). ALLOCATES (may run user
// thenable getters on resolve).
BRONZE_EMBED_API void resolvePromise(Value promise, Value value);
BRONZE_EMBED_API void rejectPromise(Value promise, Value reason);

// ---- calling into compiled code (embed.cpp) --------------------------------

// One call's outcome: the returned value, or the thrown one. `thrown` false
// with `value` set is the only success shape — there is no third state.
struct CallResult {
    Value value;
    bool thrown{false};
};

// Call a JS function value with `thisValue` and `args`, through the same
// dynamic-call machinery compiled call sites use (bronze_dynamic_call). A
// non-callable `fn` is the TypeError that machinery already raises, reported
// as a thrown result. Any throw is caught here: the host boundary is where
// propagation ends, the way `main`'s uncaught report ends it for a
// standalone program. ALLOCATES (roots the arguments).
BRONZE_EMBED_API CallResult call(Value fn, Value thisValue, std::span<const Value> args);

// `new fn(...args)` through the same machinery a compiled `new` uses
// (bronze_construct): bound functions unwrap, a Proxy takes its `construct`
// trap, and a non-constructor is the TypeError that path already raises,
// reported as a thrown result. With globalValue above, this is how a host
// reaches anything only a constructor can make — the program's own classes
// off globalThis, or `new Proxy(target, traps)` for a dataset/style-shaped
// binding. Same boundary contract as `call`. ALLOCATES.
BRONZE_EMBED_API CallResult construct(Value fn, std::span<const Value> args);

// Parse a UTF-8 JSON string into bronze heap values (objects, arrays, primitives).
// Returns the parsed Value, or thrown=true with an Error instance on syntax error.
// ALLOCATES.
BRONZE_EMBED_API CallResult parseJson(std::string_view jsonUtf8);

// Runs `body` and reports a JS throw out of it as a thrown result, as `call`
// reports one: for host code that runs embed operations (a throw helper, or
// an entry point that propagates) outside any call from JS, where nothing
// above it would catch. `body`'s returned Value is the result otherwise.
BRONZE_EMBED_API CallResult catchThrow(const std::function<Value()>& body);

// ---- value conversions (embed.cpp) -----------------------------------------

BRONZE_EMBED_API Value undefined();
BRONZE_EMBED_API Value null();
BRONZE_EMBED_API Value fromDouble(double d);
BRONZE_EMBED_API Value fromBool(bool b);
// UTF-8 in, heap string out, decoded as the WHATWG decoder does: each
// maximal ill-formed subpart (a byte that cannot lead, a sequence cut short or
// broken, an overlong, an encoded surrogate, past U+10FFFF) is U+FFFD.
// ALLOCATES.
BRONZE_EMBED_API Value fromUtf8(std::string_view utf8);

// ToNumber over primitives (an object here is the hard error rt_convert.cpp
// documents — conversions that run user code are the program's business, not
// a host accessor's).
BRONZE_EMBED_API double toDouble(Value v);
BRONZE_EMBED_API uint64_t toUint64(Value v);
BRONZE_EMBED_API int64_t toInt64(Value v);
// JS truthiness — the `if (v)` answer, never a strict-bool unbox.
BRONZE_EMBED_API bool toBool(Value v);
// The string's bytes as UTF-8 for a string value; ToString for the other
// primitives. An object is the same hard error toDouble's is. ALLOCATES for
// non-string inputs.
BRONZE_EMBED_API std::string toUtf8(Value v);

// The report a program's main makes of an uncaught throw: an Error with its
// stack, anything else inspected, without the trailing newline. For a host
// that ends a throw itself (a CallResult's `thrown`) and wants the same lines.
BRONZE_EMBED_API std::string uncaughtReport(Value thrown);

BRONZE_EMBED_API bool isUndefined(Value v);
BRONZE_EMBED_API bool isNull(Value v);
// A function object — callable through `call` above.
BRONZE_EMBED_API bool isFunction(Value v);
// Any Object-tagged heap value (functions and arrays included), which is the
// `typeof v === "object" || typeof v === "function"` envelope a host binding
// usually wants before reading properties.
BRONZE_EMBED_API bool isObject(Value v);
// A symbol primitive — the value a host must NOT hand to toUtf8/toDouble
// (7.1.17 makes that a TypeError in JS; here it is the same hard error other
// objects get), and must pass through call/getProperty untouched instead.
BRONZE_EMBED_API bool isSymbol(Value v);
// The three remaining primitive tags, by name. A host that CONVERTS values —
// one bridging them into another engine, rather than reading a property it
// already knows the type of — has to ask which primitive it is holding, and
// the coercions above cannot answer: toDouble of "5" and of 5 agree, and
// toUtf8 of 5 and of "5" agree, so a bridge built on them turns one into the
// other silently. These are the tag itself, not a coercion.
BRONZE_EMBED_API bool isNumber(Value v);
BRONZE_EMBED_API bool isBigInt(Value v);
BRONZE_EMBED_API bool isString(Value v);
BRONZE_EMBED_API bool isBool(Value v);
BRONZE_EMBED_API bool isPromise(Value v);
BRONZE_EMBED_API bool isArrayBuffer(Value v);
BRONZE_EMBED_API bool isTypedArray(Value v);

}  // namespace bronze::embed

// The companions that are part of this header's surface rather than opt-in
// (as embed_profiler.h and embed_clone.h are): a host that includes embed.h
// gets them too. Each includes embed.h itself, so either order works.
#include "embed/embed_native.h"
#include "embed/embed_typed_array.h"
#include "embed/embed_object_builder.h"
#include "embed/embed_host_class.h"
