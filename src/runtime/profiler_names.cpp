// What the compiler told the profiler of its names (profiler.h).

#include "runtime/profiler_internal.h"

#include <atomic>

namespace bronze::runtime {

namespace {
std::atomic<MirNameDescriber> g_describer{nullptr};
std::atomic<MirNameTier1Rejection> g_tier1Rejection{nullptr};
std::atomic<InterpretedLine> g_interpretedLine{nullptr};
}  // namespace

namespace {
std::mutex& samplesMutex() {
    static std::mutex mutex;
    return mutex;
}
}  // namespace

std::unique_lock<std::mutex> holdProfilerSamples() { return std::unique_lock<std::mutex>(samplesMutex()); }

std::unique_lock<std::mutex> tryHoldProfilerSamples() {
    return std::unique_lock<std::mutex>(samplesMutex(), std::try_to_lock);
}

void setMirNameDescriber(MirNameDescriber describer) noexcept {
    g_describer.store(describer, std::memory_order_release);
}

void setMirNameTier1Rejection(MirNameTier1Rejection lookup) noexcept {
    g_tier1Rejection.store(lookup, std::memory_order_release);
}

void setInterpretedLine(InterpretedLine lookup) noexcept {
    g_interpretedLine.store(lookup, std::memory_order_release);
}

MirNameTier1Rejection mirNameTier1Rejection() noexcept {
    return g_tier1Rejection.load(std::memory_order_acquire);
}

namespace profiler_detail {
MirNameDescriber mirNameDescriber() noexcept { return g_describer.load(std::memory_order_acquire); }
InterpretedLine interpretedLine() noexcept { return g_interpretedLine.load(std::memory_order_acquire); }
}  // namespace profiler_detail

}  // namespace bronze::runtime
