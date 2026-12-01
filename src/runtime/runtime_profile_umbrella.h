#pragma once

namespace bronze::runtime {

// True when BRONZE_PROFILE_RUNTIME=1 or bronze_enable_runtime_profile() armed
// the unified runtime profiler (helper calls + JS callers, IC misses, deopt
// exits, GC/allocation summary).
bool runtimeProfileEnabled() noexcept;

// Idempotently arms all four subsystems (helper profile, IC miss log, deopt
// stats, GC log) for exit reporting.
void enableRuntimeProfile();

// Subsystem arming hooks invoked by enableRuntimeProfile() or BRONZE_* envs.
void enableProfile();
void enableIcLog();
void armDeoptStatsReport();
void armGcLogReport();

}  // namespace bronze::runtime

extern "C" void bronze_enable_runtime_profile(void);
