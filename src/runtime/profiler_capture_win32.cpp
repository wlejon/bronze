// Threads stopped and walked on Windows (profiler_capture.h).

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

#include "runtime/profiler_capture.h"

#include <algorithm>
#include <cstring>

#include "runtime/profiler_internal.h"
#include "runtime/stack_sampling.h"

namespace bronze::runtime::profiler_detail {

namespace {

constexpr ULONGLONG kRefreshMs = 1000;  // between two looks at which threads there are

// The thread's registers, with it left stopped; false when it could not be.
bool stopThread(HANDLE thread, CONTEXT& ctx) {
    if (::SuspendThread(thread) == static_cast<DWORD>(-1)) return false;
    std::memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (::GetThreadContext(thread, &ctx)) return true;
    ::ResumeThread(thread);
    return false;
}

// The process's own threads, one after another. (A Toolhelp snapshot is of the
// whole system's, and takes a second on a busy one.)
using NextThread = LONG(NTAPI*)(HANDLE process, HANDLE after, ACCESS_MASK access, ULONG attributes, ULONG flags,
                                HANDLE* next);
NextThread nextThread() {
    static const auto fn =
        reinterpret_cast<NextThread>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtGetNextThread"));
    return fn;
}

}  // namespace

void captureThread(HANDLE thread, brass::FastFrame* const* topSlot, Raw& raw) {
    raw.nNative = 0;
    raw.nInterp = 0;
    CONTEXT ctx;
    if (!stopThread(thread, ctx)) return;
    raw.nNative = sampling::walkStack(&ctx, raw.pcs, raw.sps, kMaxNative);
    if (topSlot) {
        raw.nInterp = static_cast<uint32_t>(
            brass::FastInterpreter::read_suspended_frames(*topSlot, raw.frameAddrs, raw.fns, raw.locs, kMaxInterp));
    }
    ::ResumeThread(thread);
}

OtherThreads::OtherThreads(double periodMs, std::function<std::unordered_set<DWORD>()> skip)
    : periodMs_(periodMs), skip_(std::move(skip)) {
    stop_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_) thread_ = ::CreateThread(nullptr, 0, body, this, CREATE_SUSPENDED, &id_);
    if (!thread_) return;
    ::SetThreadPriority(thread_, THREAD_PRIORITY_TIME_CRITICAL);
    ::ResumeThread(thread_);
}

void OtherThreads::stop() {
    if (thread_) {
        ::SetEvent(stop_);
        ::WaitForSingleObject(thread_, INFINITE);
        ::CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stop_) ::CloseHandle(stop_);
    stop_ = nullptr;
}

bool OtherThreads::take(std::vector<Raw>& out) {
    if (!done_.load(std::memory_order_acquire)) return false;
    out.swap(raws_);
    raws_.clear();
    done_.store(false, std::memory_order_release);
    return true;
}

DWORD WINAPI OtherThreads::body(LPVOID self) {
    static_cast<OtherThreads*>(self)->run();
    return 0;
}

void OtherThreads::drop() {
    for (auto& [id, h] : threads_) ::CloseHandle(h);
    threads_.clear();
}

void OtherThreads::refresh() {
    drop();
    std::unordered_set<DWORD> skip = skip_();
    skip.insert(::GetCurrentThreadId());
    const NextThread next = nextThread();
    HANDLE last = nullptr, h = nullptr;
    std::vector<HANDLE> passed;  // closed when the walk is over, which goes on from the last
    while (next && next(::GetCurrentProcess(), last, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                        0, 0, &h) >= 0) {
        last = h;
        const DWORD id = ::GetThreadId(h);
        if (skip.count(id)) passed.push_back(h);
        else threads_.emplace_back(id, h);
    }
    for (HANDLE p : passed) ::CloseHandle(p);
}

void OtherThreads::run() {
    const auto stopped = [this](DWORD ms) { return ::WaitForSingleObject(stop_, ms) == WAIT_OBJECT_0; };
    const DWORD period = (std::max<DWORD>)(1, static_cast<DWORD>(periodMs_));
    ULONGLONG refreshed = 0;
    DWORD rest = 0;
    while (!stopped(rest)) {
        rest = period;
        // The last round has not been taken yet.
        if (done_.load(std::memory_order_acquire)) continue;
        const ULONGLONG start = ::GetTickCount64();
        if (refreshed == 0 || start - refreshed > kRefreshMs) {
            refresh();
            refreshed = start;
        }
        raws_.reserve(threads_.size());  // nothing is allocated while a thread is stopped
        for (auto& [id, handle] : threads_) {
            if (stopped(0)) break;
            CONTEXT ctx;
            Raw& raw = raws_.emplace_back();
            raw.threadId = id;
            raw.kind = kProfilerThreadOther;
            if (!stopThread(handle, ctx)) continue;
            // Its program is not to be freed under the walk. Whoever has the
            // samples may be waiting for the thread stopped here, so they are
            // asked for and not waited for; without them it has no frames.
            for (int tries = 0; tries < 2000; ++tries) {
                if (const auto held = tryHoldProfilerSamples()) {
                    raw.nNative = sampling::walkStack(&ctx, raw.pcs, raw.sps, kMaxNative);
                    break;
                }
                YieldProcessor();
            }
            ::ResumeThread(handle);
        }
        done_.store(true, std::memory_order_release);
        // Never more than half the time.
        rest = (std::max)(period, static_cast<DWORD>(::GetTickCount64() - start));
    }
    drop();
}

}  // namespace bronze::runtime::profiler_detail

#endif
