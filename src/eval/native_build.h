#pragma once

// The build of one native module (`<key>.mod.<ext>`, code_cache.h) as a job
// that can be handed to another process: a large program's takes gigabytes and
// a minute or more, which the app it is for should neither hold nor wait out
// when it closes. code_cache_native.cpp queues the jobs and builds them;
// native_build_process.cpp carries one to a process of its own.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "eval/code_cache.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"

namespace bronze::eval::cache::detail {

// A program of up to this many functions compiles in ~15 ms.
constexpr size_t kSmallProgram = 64;

struct NativeBuildJob {
    std::string dir;
    uint64_t maxBytes = 0;
    Digest key;
    uint64_t bzcChecksum = 0;
    std::string resName;
    std::string entryText;
    size_t functionCount = 0;  // 0: not known
    EvalOptions options;
    bronze::eval::detail::CompileInputs inputs;
    std::chrono::steady_clock::time_point readyAt{};

    bool small() const { return functionCount > 0 && functionCount <= kSmallProgram; }
};

// Builds `job` in this process, on the calling thread and the threads kept for
// such work. True when the module is there; why not is said on stderr and, if
// `errorOut` is non-null, written there as well.
bool buildNativeModuleHere(const NativeBuildJob& job, const std::atomic<bool>* cancel,
                           std::string* errorOut = nullptr);

// Everything of `job` that decides what is built, and back. What is read back
// is proved the same program by its key (runNativeBuild).
std::string packNativeBuildJob(const NativeBuildJob& job);
bool unpackNativeBuildJob(std::string_view bytes, NativeBuildJob& job);

// Whether this executable builds in a process of its own
// (serveNativeBuilds).
bool nativeBuildsHaveProcess();

// One build in a process of its own. That process ends with this one, however
// this one ends: it holds one end of a channel and leaves when the other goes.
class NativeBuildProcess {
public:
    // Null with `err` set when no process could be started.
    static std::shared_ptr<NativeBuildProcess> start(std::string& err);
    // Hands the job over and waits for the process to end. True when the
    // module was built; else `err` says why, empty when the process said it
    // itself or was ended by stop().
    bool run(const NativeBuildJob& job, std::string& err);
    // Ends it at once, from any thread. run() returns without waiting for the
    // system to take the process's memory back.
    void stop();
    ~NativeBuildProcess();

private:
    struct State;
    explicit NativeBuildProcess(std::shared_ptr<State> state);
    std::shared_ptr<State> state_;
};

}  // namespace bronze::eval::cache::detail
