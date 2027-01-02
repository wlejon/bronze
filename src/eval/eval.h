#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <filesystem>
#include "codegen-brass/brass_tiered_engine.h"
#include "embed/embed.h"
#include "modules/modules.h"
#include "runtime/host_globals.h"
#include "runtime/value.h"

namespace bronze::eval {

// Where a compile is, for a host showing progress while it runs elsewhere.
// `phase` is one of "load" (the module graph read and parsed), "cache" (a
// stored program found valid), "infer", "lower", "codegen" and "done";
// `fraction` rises from 0 to 1 and is an estimate weighted by what each phase
// typically costs, not a measurement.
struct CompileProgress {
    const char* phase = "";
    double fraction = 0.0;
};

// Whether a compile used the on-disk code cache (src/eval/code_cache.h).
enum class CodeCacheStatus : uint8_t {
    Off,     // no cache directory, or nothing cacheable
    Hit,     // the stored IL was valid and the front end was skipped
    Miss,    // compiled from source (no entry, or a stale or damaged one)
};

struct EvalOptions {
    std::string filename = "<eval>";
    std::vector<std::string> hostGlobals = {};
    bool retainSource = true;
    std::vector<modules::ModuleRoot> moduleRoots = {};
    std::filesystem::path entryResolvesAs = {};
    // The program is a classic script, or a page's classic scripts joined into
    // one unit: its top-level `var`s and function declarations are properties
    // of the global object, as on the web, not bindings of the unit. Each
    // script's are instantiated at its start — a function declared in a later
    // script does not exist while an earlier one runs — and a `var` holds what
    // the global object holds, so another unit, an `eval`, or `window.x` sees
    // and changes the same thing. `let`, `const` and `class` at top level are
    // the unit's own bindings, which every other unit of the realm finds by
    // name too (runtime/script_scope.h). In a joined unit each script after the first starts with
    // a statement `globalThis.<classicScriptMarker> = <n>;`, and the scripts
    // are what lies between them; without a marker the program is one script.
    // A Directive Prologue right after a marker is that script's own: a
    // `"use strict"` there makes that script strict and no other.
    bool classicScript = false;
    std::string classicScriptMarker = {};
    // The program is the text of an `eval`: what the host's DynamicEvalHook
    // was given as its scope, empty for the global scope. Its `var`s and
    // functions go where 19.2.1.3 puts them, its `let`, `const` and `class`
    // are its own, and running it is no checkpoint for promise jobs. Not with
    // classicScript.
    std::optional<std::string> evalCode = std::nullopt;
    // When the unit's top level has run, each of its top-level `var`s and
    // function declarations is assigned to the global object property of
    // its name, so a later unit, or a page, sees what this one declared. The
    // unit keeps its own bindings (a later write to the property does not
    // change them). For a host's driver script, which outlives the pages it
    // drives and defines helpers they call; a page's module script or a
    // program leaves nothing on the global object.
    bool publishTopLevel = false;
    // No native-manifest option: the evaluator reads the natives this thread's
    // host registered (embed::registerNative) directly, and binds the program
    // to them before it runs.
    //
    // When set, the program's entry runs inside a beginModuleLoad/endModuleLoad
    // bracket (embed.h) and the handle is written here, so the host can later
    // unloadModule it — the root spans the program registered stop being roots
    // and its heap graph can die. This is what a host that swaps a whole
    // program for a newer version of itself passes; an eval() or new Function()
    // from inside a running program passes nothing and its registrations join
    // whatever bracket is current, exactly as before. The machine code is
    // retained either way (retainProgram): closures hold raw code pointers
    // into it, and the unload contract keeps the image mapped.
    embed::ModuleHandle* moduleHandleOut = nullptr;
    // Keep the program for the life of the process, as a host-loaded module
    // is, without a handle: its root spans are permanent and its machine code
    // is never freed, so compiled callers may enter its functions directly
    // (TieredEngineConfig::livesForProcess). For a process's own top-level
    // program, `bronze run`'s; never for an eval() or new Function(), whose
    // programs the collector frees once nothing reaches them.
    bool livesForProcess = false;
    // `livesForProcess` where the program defines a function; one that defines
    // none is freed once it has run, as an eval()'s is. For a unit that loads
    // a module and may be asked for again and again, as an import() of a path
    // made at run time is: the first brings the module's functions, which its
    // registry keeps, and each later one only binds what is loaded.
    bool livesWithFunctions = false;
    bool emitDebugInfo = false;
    bool moduleRegistry = false;
    // With moduleRegistry: publish the entry file itself too
    // (modules::ModuleOptions::publishEntry), for a host whose entry is a
    // module FILE another unit may import — a page's `<script type="module"
    // src>`. Never for a driver script or inline script text.
    bool publishEntry = false;
    std::vector<std::string> externalModules = {};
    std::vector<std::string> runningModules = {};  // captured with them (modules::ModuleOptions::runningModules)
    // With moduleRegistry: an `import()` is answered as the program runs
    // (modules::ModuleOptions::importsAtRun), by the hook that
    // installDefaultDynamicHooks installs, which `madeByImport` is for.
    bool importsAtRun = false;
    bool madeByImport = false;
    // With moduleRegistry, a program in which a module awaits at its top level
    // before others are evaluated runs in steps (CompiledScript::plan), some of
    // them after runCompiledScript has returned. runCompiledScript sets these
    // for each: the step, and the handle of the program where it has one.
    std::optional<modules::EvaluationPart> part = {};
    embed::ModuleHandle moduleHandle = 0;
    // How a host has a step compiled: calls `compile`, on any thread, and gives
    // what it does. Empty: it is called where the step runs.
    std::function<std::unique_ptr<struct CompiledScript>(
        const std::function<std::unique_ptr<struct CompiledScript>()>& compile)>
        compilesSteps = {};
    // Compile once for every thread that runs the same program. A tiered
    // program's writable module data is per thread (bronze_module_instance),
    // so one compiled program can run on any number of threads, each run
    // starting from fresh globals and caches, and sharing the code each
    // tier-up and OSR compile installs. With this set, a program compiled
    // with the same sources and options as one compiled before (by any
    // thread, with this set) is that program, unless this thread already ran
    // it: then it is compiled again, as a second evaluation on one thread
    // must start from fresh module data. For a host that runs one script on
    // many threads, as workers do.
    bool shareAcrossThreads = false;
    // With `shareAcrossThreads`: the program belongs to the threads that run
    // it, and is freed when the last of them ends; one that asks for it while
    // any still runs it gets the same program. Otherwise a shared program is
    // kept for the life of the process. For a script that may be one made up
    // for one thread and never seen again, as a Worker's from a blob is: a
    // host that makes many would keep the compiled code of every one.
    bool freedWithThreads = false;
    // With `moduleRegistry`: `externalModules` is the registry's list as
    // captured (captureThreadInputs), even when empty, and the compile does
    // not ask the realm again — the compiling thread may not be the realm's.
    bool externalModulesCaptured = false;
    // The natives manifest to compile against in place of this thread's
    // registry (embed::nativeManifestJson), captured on the thread that will
    // run the program; "" means none. The program's import table is then
    // bound by runCompiledScript, on the running thread, rather than by the
    // compile.
    std::optional<std::string> nativeManifestJson = std::nullopt;
    // The on-disk code cache (src/eval/code_cache.h): a directory where a
    // compile keeps its IL, keyed by everything the compile reads, so an
    // unchanged program skips parsing, inference and lowering next time.
    // Empty: no cache. Bounded to `codeCacheMaxBytes`, oldest entries first.
    std::string codeCacheDir = {};
    // Entries that came with the program, finished: looked at before
    // `codeCacheDir`, never written. Only one with its native module counts.
    std::string codeCacheBrought = {};
    uint64_t codeCacheMaxBytes = uint64_t{256} << 20;
    // The unit's native module (seconds of compiling behind the program, and
    // megabytes of the cache) is built only once the unit comes a second time,
    // out of the cache: for a script that is often made up as it is needed and
    // never seen again, as a Worker's from a blob is.
    bool nativeOnceReused = false;
    // Called on the compiling thread at each phase boundary.
    std::function<void(const CompileProgress&)> onProgress = {};
    // docs/type-feedback.md, "Harvest". `feedbackInPath` (ahead-of-time
    // modules only: buildModule / loadModule): a type-feedback
    // file, a `--feedback-out` profile or an inline-cache harvest, that the
    // build specializes on as `bronze build --feedback-in` does; its bytes are
    // part of the module key, so a new file is a new module. A missing file
    // is no profile; one that is not this program's stops buildModule before
    // code generation (ModuleBuildResult::profileStale).
    // `harvestOutPath`: the run's inline caches and counters are read back
    // into this file (embed::harvestInlineCaches; written by
    // embed::writeInlineCacheHarvests and at exit), the profile a buildModule
    // of the same text and options specializes on. For compileScript /
    // compileFile it makes the compile one TO BE HARVESTED, an app's first
    // run: lowered as buildModule lowers (so the harvest numbers its sites as
    // that build does), its code counting function entries, loops, calls and
    // slow arms in every tier, not served from or stored in the code cache;
    // runCompiledScript arms the harvest. For runModule, a module built on no
    // profile is harvested so (one built on a profile it used never is).
    std::string feedbackInPath = {};
    std::string harvestOutPath = {};
    // buildModule only: threads for the per-function work of code generation
    // (BrassBackend::setBuildThreads, `bronze build -j`). 0 is every hardware
    // thread, 1 the compiling thread alone; the module's bytes, and so its
    // record and key, are the same at any count.
    size_t buildThreads = 0;
    // Host-handled non-JS ES module extensions (e.g. ".bk") and callback.
    std::vector<std::string> extraModuleExtensions = {};
    modules::CustomModuleLoader customModuleLoader = {};
    // Asked before each module file is read (ModuleOptions::accessCheck),
    // on a cache hit too, for every file the cached program was built from.
    modules::ModuleAccessCheck moduleAccessCheck = {};
    // What the host says about JSX, conditions and development builds over
    // what a tsconfig.json beside the program does (ModuleOptions::settings).
    modules::CompileSettings settings = {};
};

struct CompiledScript {
    std::shared_ptr<BrassTieredProgram> program;
    std::string resName;
    std::string errorMessage;
    bool success = false;
    CodeCacheStatus cacheStatus = CodeCacheStatus::Off;
    // Why a cache lookup missed ("no entry", "source changed", ...), for a
    // host's log; empty on a hit or with no cache.
    std::string cacheNote;
    // The native import table runCompiledScript binds before the entry runs,
    // when the compile used a captured manifest; empty otherwise.
    std::string deferredNativeTable;
    // A compile to be harvested (EvalOptions::harvestOutPath): the program's
    // IC identity and the file runCompiledScript arms the harvest with.
    const void* harvestIdentity = nullptr;
    std::string harvestOutPath;
    // Cached native machine-code module loaded directly from code-cache
    // (`<key>.mod.<ext>` beside `<key>.bzc`), plus fallback entry text in case
    // the same `(thread, realm)` runs this key twice without unloadModule.
    std::shared_ptr<struct LoadedModule> nativeModule;
    std::string nativeFallbackEntryText;
    // Steps: the program is not one but these, each compiled by `compileStep`
    // when its turn comes.
    modules::EvaluationPlan plan;
    std::function<std::unique_ptr<CompiledScript>(const EvalOptions&)> compileStep;
};

// Everything a compile reads from the CALLING thread's runtime state — its
// host globals, its registered natives, its realm's module registry — copied
// into `options`, so that compileScript/compileFile may then run on any
// thread and build the program the calling thread would have. The program is
// still run (runCompiledScript) on the calling thread.
BRONZE_EMBED_API void captureThreadInputs(EvalOptions& options);

// Retains a compiled program for the process lifetime so its code, data
// image and function pointers remain valid across executions. At exit the
// retained programs' background compiles are stopped.
BRONZE_EMBED_API void retainProgram(std::shared_ptr<BrassTieredProgram> program);

// Drops every retained program's queued background compiles (tier-ups and
// OSR entries, which all run on brass's one process-wide compile pool) and
// waits out the ones running; later tier-ups queue again. For a host
// shutting its engine down while the process lives on. At exit the pool
// itself is shut down as well.
BRONZE_EMBED_API void stopBackgroundCompiles();

// For a thread that ran programs with EvalOptions::freedWithThreads, as the
// last thing it does: stops what compiles for them in the background. Their
// release, in the thread's teardown, would otherwise wait for those threads,
// and on Windows a thread being torn down holds the loader lock, which they
// need to end.
BRONZE_EMBED_API void endThreadPrograms();

// The code cache's native modules queued or being built now
// (docs: the `.mod` beside a `.bzc`, built off the page thread for the next
// launch): for a host's loading screens and work status.
BRONZE_EMBED_API int nativeBuildsInFlight();

// Called once, on the thread that found it, for the first native module the
// system would not load though its file is there (Windows refuses an unsigned
// one where code must be signed). The program runs all the same, compiled as
// it goes, which is slower: a host says so in its own log. With none set it
// goes to stderr. Set before the first eval.
using NativeModuleRefused = void (*)(const char* path, const char* why);
BRONZE_EMBED_API void onNativeModuleRefused(NativeModuleRefused fn);

// For a host's main() to call first, before it reads its arguments: the native
// modules of large programs are then built by this executable run again as
// `<executable> <argument>`, a process at the lowest priority that ends with
// this one and holds the gigabytes such a build takes. In that process this
// call does the build and does not return. A host that never calls it builds
// them in its own process; one that calls it must do so on every path of its
// main(), or the process it starts would be another copy of the program.
BRONZE_EMBED_API void serveNativeBuilds(int argc, char** argv, const char* argument);

// Result of a synchronous compile-only code-cache build (buildCodeCacheEntry).
struct CodeCacheBuildResult {
    bool success = false;
    bool current = false;        // valid .bzc and .mod already existed
    bool skippedNative = false;  // e.g. livesWithFunctions with <= 1 function
    std::string keyHex;
    std::string errorMessage;
    std::vector<std::string> filesRead;
    std::vector<std::string> publishedModules;
    size_t functionCount = 0;
};

// Synchronously builds `<options.codeCacheDir>/<key>.bzc` and `.mod.<ext>`
// with the exact same key as `compileScript`, without executing the program.
BRONZE_EMBED_API CodeCacheBuildResult buildCodeCacheEntry(std::string_view source, const EvalOptions& options);

// Destroys every retained program.
BRONZE_EMBED_API void clearRetainedPrograms();

// Compiles a script. Safe to invoke on background worker threads; the
// program runs on whichever thread runs it (runCompiledScript).
BRONZE_EMBED_API std::unique_ptr<CompiledScript> compileScript(std::string_view source, const EvalOptions& options = {});

// Compiles a file and its module graph, as compileScript does a script.
BRONZE_EMBED_API std::unique_ptr<CompiledScript> compileFile(const std::string& filePath, const EvalOptions& options = {});

// Executes a previously compiled script on the mutator thread and returns the result.
BRONZE_EMBED_API embed::CallResult runCompiledScript(std::unique_ptr<CompiledScript> script, const EvalOptions& options = {});

// Evaluates a script in memory using the Brass JIT and returns the result as a CallResult.
// If code execution throws an exception, CallResult::thrown is true and value is the thrown error.
BRONZE_EMBED_API embed::CallResult evalScript(std::string_view source, const EvalOptions& options = {});

// Evaluates a file and its transitive module graph directly in memory via Brass JIT.
BRONZE_EMBED_API embed::CallResult evalFile(const std::string& filePath, const EvalOptions& options = {});

// Evaluates a script in memory and returns the Value directly.
// If the script throws, rethrows the thrown value into the caller (runtime/exception.h).
BRONZE_EMBED_API Value evalScriptDirect(std::string_view source, const EvalOptions& options = {});

// Compiles and returns a dynamic function object of the requested kind (Ordinary, Generator,
// Async, AsyncGenerator).
// Takes arguments matching the Function constructor (parameters followed by body).
// If compilation fails, throws a SyntaxError.
BRONZE_EMBED_API Value evalFunction(runtime::DynamicFunctionKind kind, std::span<const Value> args);

// Helper overload taking params and body as strings.
BRONZE_EMBED_API Value evalFunction(std::span<const std::string> params, std::string_view body,
                                    runtime::DynamicFunctionKind kind = runtime::DynamicFunctionKind::Ordinary);

// Installs Bronze's native in-memory JIT evaluator as the dynamic eval and function hooks.
BRONZE_EMBED_API void installDefaultDynamicHooks();

// ---- Ahead-of-time modules --------------------------------------------------
//
// A script compiled to a loadable native module (DLL / .so / .dylib) instead
// of being handed to the tiered engine: the front end and inputs are exactly
// those compileScript uses for the same text and options (eval_internal.h),
// lowering is the ahead-of-time front end a `bronze build` runs (lower.h
// lowerAheadOfTime), and brass's own image writer puts the result on disk
// (codegen-brass/module_image.h), so building one needs no linker or
// toolchain on the machine. The module imports the shared runtime: it is
// loaded into a process that already runs that runtime, never on its own.
//
// Beside the module goes a record of what the compile read (code_cache.h,
// module records): its key, every source file's digest and the graph's module
// resolution. loadModule checks the record against the text and options of
// the run at hand, so a module is used only while it is still the program
// compileScript would build — any edit, any other host global, native or
// registry entry, any BRONZE_* switch, another runtime ABI, and the host
// compiles instead. Machine code that is file-backed rather than built per
// process is the point: a host's processes share its pages clean.

struct ModuleBuildResult {
    bool success = false;
    std::string errorMessage;
    // Every file the module graph read from disk (generic paths): the module
    // files a program built with moduleRegistry publishes, for a host
    // predicting the registry a later unit will be compiled against.
    std::vector<std::string> filesRead;
    // The build read EvalOptions::feedbackInPath and the file is this
    // module's: a harvest taken from a build of the same text, whether or not
    // anything in it ran often enough to specialize on, or a profile that
    // specialized a function (a harvest of another build, or a profile naming
    // nothing here, is not used); such a module is not harvested again.
    bool feedbackApplied = false;
    // EvalOptions::feedbackInPath named a file that is not this module's
    // (the harvest of another text, options or compiler): nothing was built
    // (success false), and the file is the host's to drop.
    bool profileStale = false;
    // On a harvest: the module's functions, and those the harvested run never
    // entered or entered only a few times, which compile COLD
    // (il::Function::heat Never and Entered; docs/type-feedback.md).
    uint32_t functions = 0;
    uint32_t coldFunctions = 0;
};

// Compiles `source` as compileScript would with `options`, writes the module
// to `modulePath` and its record to `recordPath`. The record names the module
// by its bare file name: the two belong in one directory, and move together.
BRONZE_EMBED_API ModuleBuildResult buildModule(std::string_view source, const EvalOptions& options,
                                               const std::string& modulePath, const std::string& recordPath);

// A module whose record matched, mapped and ready to run on this thread.
struct LoadedModule {
    bool ok = false;
    // When !ok: what differed from the record, or why the image is unusable.
    std::string why;
    std::string modulePath;
    std::string resName;
    void* entry = nullptr;
    // The image's IC identity record (`<entry>_ic_identity`,
    // bronze_abi_layout.h): what embed::harvestInlineCaches takes.
    const void* icIdentity = nullptr;
    // A module built on a harvest that made functions cold: how often the
    // run entered each of them so far, one word a function of the module
    // (`coldEntryCount` words; null for none). A cold function entered often
    // says the harvest missed what this run does.
    const uint64_t* coldEntries = nullptr;
    uint32_t coldEntryCount = 0;
    // The module's native-imports table (validated read-only on the mutator
    // thread) and per-thread instance slot cell (detects same-thread re-entry).
    void* nativeImportsTable = nullptr;
    const uint64_t* moduleSlotCell = nullptr;
};

// Checks the record at `recordPath` against `source` and `options`, then maps
// the module beside it, compares its ABI stamp with this runtime's and binds
// its native import table from this thread's registry. Never fatal: a module
// that is stale or unusable is reported in `why` and left unrun.
BRONZE_EMBED_API LoadedModule loadModule(std::string_view source, const EvalOptions& options,
                                         const std::string& recordPath);

// Runs a loaded module's top level as runCompiledScript runs a compiled
// script: one root frame, the module-load bracket when
// `options.moduleHandleOut` is set, the microtask checkpoint, and the same
// result (a thrown value, a top-level-await promise, or the trailing
// expression's value). The image stays mapped for the life of the process,
// as a JIT program's code does: closures hold raw pointers into it.
BRONZE_EMBED_API embed::CallResult runModule(const LoadedModule& module, const EvalOptions& options);

// Merges two type-feedback harvest files (`priorPath` and `currentPath`) when
// both share the same IC layout digest and writes the merged profile to
// `outPath`. Returns true on a successful merge; returns false (leaving
// `outPath` untouched) if either file cannot be loaded or their digests differ.
BRONZE_EMBED_API bool mergeFeedbackProfiles(const std::string& priorPath, const std::string& currentPath,
                                            const std::string& outPath);

}  // namespace bronze::eval
