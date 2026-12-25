#pragma once

// The script-armed sampling profiler: the same suspend-and-walk sampler as
// BRONZE_SAMPLE (sampler.h), started and stopped by the host at run time over
// a window of its own choosing, with the result handed back as data rather
// than written at exit. The host reaches it through embed/embed_profiler.h.
//
// Threads are sampled only once registered (registerProfilerThread, called on
// the thread itself: it is what captures the thread's interpreter frame chain,
// which is thread-local), or, with `processThreads`, every thread of the
// process. Nothing runs while stopped: no sampler thread exists, and a
// registration is one mutex and one push, once per thread.
//
// Each sample is one suspended thread's native stack, walked through the
// modules' unwind data and brass's JIT tables (stack_sampling.h), plus the
// FastInterpreter frames running on it. Every frame is classified right after
// the thread is resumed, while the code it names is still installed:
//
//   interpreter   a JS function the fast interpreter was running (Tier 0)
//   tier 1        brass baseline JIT code
//   tier 2        brass optimizing JIT code ("tier 2 osr" entered mid-loop)
//   aot           a JS function compiled ahead of time (an app.dll, bro's own)
//   stub          JIT trampolines and lazy-link stubs
//   native        everything else: runtime helpers, the host, the OS
//
// A JS function the baseline tier (tier 1) rejected carries why
// (ProfilerFunction::tier1Rejected): it has no tier-1 rows, and goes from the
// interpreter straight to tier 2 once it is hot.
//
// Self time goes to the innermost frame that is not the interpreter's own
// dispatch loop, so a function the interpreter runs is billed for its
// bytecode while a runtime helper it calls is billed to the helper.
//
// Each sample also keeps when it was taken and, for the main thread, the
// host's tag at that moment (ProfilerOptions::tag: which part of its frame it
// is in), so a stop with `paths` can give back every sample with its call path.
//
// Windows x64, Linux x64 and arm64 macOS; elsewhere start() reports that it
// is unsupported.

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct bronze_fn_desc;

namespace bronze::runtime {

enum ProfilerThreadKind : uint32_t {
    kProfilerThreadMain = 1,
    kProfilerThreadWorker = 2,
    kProfilerThreadOther = 4,
};

struct ProfilerOptions {
    uint32_t hz = 1000;  // clamped to [50, 4000]
    // A mask of ProfilerThreadKind: which REGISTERED threads to sample.
    uint32_t threads = kProfilerThreadMain;
    // Every other thread of the process too (compile workers, audio, the
    // host's), reported as kind "other".
    bool processThreads = false;
    // How often those are looked at, when less often than `hz` (0: as often).
    // There may be dozens, mostly asleep, and each is stopped for its sample.
    uint32_t otherHz = 0;
    // Read with each sample of a main thread, and kept with it
    // (ProfilerSample::tag). Outlives the profile. Null: every tag is 0.
    const std::atomic<uint32_t>* tag = nullptr;
};

struct ProfilerStopOptions {
    bool callers = false;  // caller -> callee edges
    bool text = false;     // a text table, the shape BRONZE_SAMPLE prints
    uint32_t top = 40;     // rows per text table
    // Per function (functions, edges, text). Without them nothing is
    // symbolized, and any thread may stop.
    bool functions = true;
    // Every sample with its call path (paths, sites, log). Needs `functions`.
    bool paths = false;
    // Per source line (lineStacks), of the files this accepts; none when empty.
    std::function<bool(std::string_view file)> lines;
};

struct ProfilerLine {
    std::string file;
    uint32_t line = 0;
};

// The JS source lines some samples were at, innermost first: each line that of
// the call in progress there. A line repeated by recursion is there once in a
// row, and the outermost of a deep stack are left out.
struct ProfilerLineStack {
    std::vector<ProfilerLine> lines;
    uint64_t count = 0;
};

struct ProfilerFunction {
    std::string name;
    std::string tier;    // see the header comment
    std::string module;  // the image a native or aot frame is in; "jit" / "interpreter"
    std::string file;    // a JS function's source file, when known
    uint32_t line = 0;   // its definition line, when known
    // Why the baseline tier rejected this JS function ("" if it did not, or
    // for a row that is no JS function of a loaded program).
    std::string tier1Rejected;
    uint64_t self = 0;
    uint64_t total = 0;
};

struct ProfilerEdge {
    uint32_t caller = 0;  // index into functions
    uint32_t callee = 0;
    uint64_t count = 0;
};

struct ProfilerThread {
    uint32_t id = 0;
    std::string kind;  // "main", "worker", "other"
    std::string name;
    uint64_t samples = 0;
};

// A call path is a node and its parents out to the thread's first frame. A
// function called from two lines of its caller has a node for each.
inline constexpr uint32_t kProfilerNoPath = UINT32_MAX;
struct ProfilerPath {
    uint32_t parent = kProfilerNoPath;  // index into paths, always a lower one
    uint32_t function = 0;              // index into functions
    uint32_t site = 0;                  // index into sites: the JS line it is at, 0 for none
};

struct ProfilerSample {
    double timeMs = 0;    // since the start
    uint32_t path = 0;    // index into paths: the innermost frame
    uint32_t thread = 0;  // index into threads
    uint32_t tag = 0;     // ProfilerOptions::tag, on a main thread
};

struct ProfilerResult {
    uint32_t hz = 0;
    double durationMs = 0;
    // Times the sampler looked at its threads. A pass that overruns delays the
    // next, so a sample stands for durationMs / passes, not for 1 / hz.
    uint64_t passes = 0;
    uint64_t otherPasses = 0;  // of those, the ones that took in kind "other" (otherHz)
    uint64_t samples = 0;
    bool truncated = false;
    std::vector<ProfilerFunction> functions;  // by self, then total, descending
    std::vector<ProfilerEdge> edges;          // by count, descending
    std::vector<ProfilerThread> threads;
    std::vector<ProfilerLineStack> lineStacks;  // by count, descending
    // With ProfilerStopOptions::paths.
    std::vector<ProfilerPath> paths;
    std::vector<ProfilerLine> sites;  // [0] is no line
    std::vector<ProfilerSample> log;  // in the order taken
    std::string text;
};

void registerProfilerThread(uint32_t kind, std::string_view name);
void unregisterProfilerThread();

bool profilerStart(const ProfilerOptions& options, std::string* error);
bool profilerRunning();
// Stops the sampler, joins it and aggregates. False with `*error` when no
// profile is running.
bool profilerStop(const ProfilerStopOptions& options, ProfilerResult& out, std::string* error);

// A MIR function name (what the interpreter and brass's JIT registry know a
// function by) to the descriptor of the JS function it compiles, installed by
// the engine that loads programs (codegen-brass's tiered image). Called from
// the sampler thread, never while a target is suspended.
/// Held while samples are taken and named. A program that is to be freed takes
/// it to leave what the namers below search, as a sampled frame is only the
/// address of its function until it is named.
std::unique_lock<std::mutex> holdProfilerSamples();
/// The same without waiting: empty when another has them.
std::unique_lock<std::mutex> tryHoldProfilerSamples();

using MirNameDescriber = const bronze_fn_desc* (*)(std::string_view mirName);
void setMirNameDescriber(MirNameDescriber describer) noexcept;

// The JS source line an interpreted frame is at, by its brass::Function and
// brass::DebugLoc: the innermost, inside a call compiled in place. Installed by
// the same engine, called from the sampler thread. False when it is in no
// loaded program.
using InterpretedLine = bool (*)(const void* function, const void* debugLoc, const char*& file, uint32_t& line);
void setInterpretedLine(InterpretedLine lookup) noexcept;

// A MIR function name to why the baseline tier rejected it ("" if it did
// not), installed by the same engine. Called at stop, on the stopping thread.
using MirNameTier1Rejection = std::string (*)(std::string_view mirName);
void setMirNameTier1Rejection(MirNameTier1Rejection lookup) noexcept;
MirNameTier1Rejection mirNameTier1Rejection() noexcept;

}  // namespace bronze::runtime
