#include "embed/embed_profiler.h"

#include "runtime/stack_sampling.h"
#include "runtime/sampler.h"

namespace bronze::embed {

void profilerRegisterThread(uint32_t kind, std::string_view name) { runtime::registerProfilerThread(kind, name); }

void profilerUnregisterThread() { runtime::unregisterProfilerThread(); }

bool profilerStart(const runtime::ProfilerOptions& options, std::string* error) {
    return runtime::profilerStart(options, error);
}

uint32_t walkSuspendedStack(const void* context, uint64_t* pcs, uint32_t maxFrames) {
    return runtime::sampling::walkStack(context, pcs, nullptr, maxFrames);
}

bool profilerRunning() { return runtime::profilerRunning(); }

bool profilerStop(const runtime::ProfilerStopOptions& options, runtime::ProfilerResult& out, std::string* error) {
    return runtime::profilerStop(options, out, error);
}

std::unique_lock<std::mutex> holdProfilerSamples() { return runtime::holdProfilerSamples(); }
void setMirNameDescriber(runtime::MirNameDescriber describer) { runtime::setMirNameDescriber(describer); }

void setMirNameTier1Rejection(runtime::MirNameTier1Rejection lookup) { runtime::setMirNameTier1Rejection(lookup); }

void setInterpretedLine(runtime::InterpretedLine lookup) { runtime::setInterpretedLine(lookup); }

void samplerReportNow() { runtime::samplerReportNow(); }

}  // namespace bronze::embed
