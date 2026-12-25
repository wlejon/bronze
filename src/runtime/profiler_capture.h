#pragma once

// profiler_capture.h: one stopped thread's frames, as the profiler takes them
// before anything is named (profiler.cpp).

#include <cstdint>
#include <string>

#include <brass/mir/function.hpp>
#include <brass/vm/fast_interpreter.hpp>

#if defined(_WIN32)
#include <atomic>
#include <functional>
#include <unordered_set>
#include <utility>
#include <vector>

#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace bronze::runtime::profiler_detail {

#if defined(_WIN32)
using ThreadId = DWORD;
using ThreadHandle = HANDLE;
constexpr ThreadHandle kNoThread = nullptr;
#elif defined(__APPLE__)
using ThreadId = uint64_t;           // pthread_threadid_np
using ThreadHandle = mach_port_t;    // a send right of our own, released at unregister
constexpr ThreadHandle kNoThread = MACH_PORT_NULL;
#else
using ThreadId = uint64_t;           // kernel tid (SYS_gettid)
using ThreadHandle = uint64_t;       // kernel tid
constexpr ThreadHandle kNoThread = 0;
#endif

constexpr uint32_t kMaxNative = 64;
constexpr uint32_t kMaxInterp = 64;

// One suspended thread's raw capture, resolved after it is resumed.
struct Raw {
    ThreadId threadId = 0;
    uint32_t kind = 0;
    uint32_t tag = 0;      // ProfilerOptions::tag, a main thread's
    std::string nameCopy;  // copied from the registry while its lock is held
    uint32_t nNative = 0;
    uint32_t nInterp = 0;
    uint64_t pcs[kMaxNative];
    uint64_t sps[kMaxNative];
    const void* frameAddrs[kMaxInterp];
    const brass::Function* fns[kMaxInterp];
    brass::DebugLoc locs[kMaxInterp];
    // arm64: frame 1 is the link register, which a frameless leaf's caller
    // is only in; dropped at record when it names frame 0's own function
    // (a stale LR from a call the function made earlier).
    bool lrFrame = false;
};

#if defined(_WIN32)
/// A registered thread's frames, those of the interpreter at `topSlot` too.
/// The caller holds the samples (holdProfilerSamples).
void captureThread(HANDLE thread, brass::FastFrame* const* topSlot, Raw& raw);

/// The process's threads that are not registered, sampled by a thread of its
/// own. A thread that waits runs for a moment to be stopped, and on a machine
/// whose cores are all busy it queues for one to do so: dozens of them take a
/// tenth of a second and more, in which the program's own threads would go
/// unsampled.
class OtherThreads {
public:
    /// `skip` has the threads that are not to be stopped here.
    OtherThreads(double periodMs, std::function<std::unordered_set<DWORD>()> skip);
    ~OtherThreads() { stop(); }
    OtherThreads(const OtherThreads&) = delete;
    OtherThreads& operator=(const OtherThreads&) = delete;

    /// A round that is done, into `out`; false when there is none since the last.
    bool take(std::vector<Raw>& out);
    /// No more rounds. What was reached of the one under way is there to take.
    void stop();
    DWORD id() const { return id_; }

private:
    static DWORD WINAPI body(LPVOID self);
    void run();
    void refresh();
    void drop();

    double periodMs_;
    std::function<std::unordered_set<DWORD>()> skip_;
    std::vector<std::pair<DWORD, HANDLE>> threads_;
    std::vector<Raw> raws_;
    std::atomic<bool> done_{false};
    HANDLE stop_ = nullptr;  // an event
    HANDLE thread_ = nullptr;
    DWORD id_ = 0;
};
#endif

}  // namespace bronze::runtime::profiler_detail
