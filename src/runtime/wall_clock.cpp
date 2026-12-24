#include "runtime/wall_clock.h"

#include <atomic>
#include <chrono>
#include <cmath>

namespace bronze::runtime {

namespace {
std::atomic<double (*)()> g_clock{nullptr};
}

double rtWallClockMs() {
    if (double (*clock)() = g_clock.load(std::memory_order_acquire)) return std::floor(clock());
    const auto since = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(since).count());
}

void rtSetWallClock(double (*nowMs)()) { g_clock.store(nowMs, std::memory_order_release); }

}  // namespace bronze::runtime
