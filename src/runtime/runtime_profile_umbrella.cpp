#include "runtime/runtime_profile_umbrella.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace bronze::runtime {

namespace {

std::atomic<bool> g_runtimeProfileEnabled{false};

struct AutoRuntimeProfileInit {
    AutoRuntimeProfileInit() {
        const char* env = std::getenv("BRONZE_PROFILE_RUNTIME");
        if (env && std::strcmp(env, "1") == 0) {
            enableRuntimeProfile();
        }
    }
} s_autoRuntimeProfileInit;

}  // namespace

bool runtimeProfileEnabled() noexcept {
    return g_runtimeProfileEnabled.load(std::memory_order_relaxed);
}

void enableRuntimeProfile() {
    g_runtimeProfileEnabled.store(true, std::memory_order_relaxed);
    enableProfile();
    enableIcLog();
    armDeoptStatsReport();
    armGcLogReport();
}

}  // namespace bronze::runtime

extern "C" void bronze_enable_runtime_profile(void) {
    bronze::runtime::enableRuntimeProfile();
}
