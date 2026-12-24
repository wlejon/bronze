// The sampler against a thread that loads and unloads DLLs. It stops that
// thread at any instruction, the loader's lock held included, so a walk that
// waits for the lock never lets it go again.

#ifdef _WIN32

#include <doctest/doctest.h>
#include <windows.h>

#include <ostream>
#include <string>

#include "runtime/profiler.h"

using namespace bronze;

TEST_CASE("profiler samples a thread inside the loader") {
    runtime::registerProfilerThread(runtime::kProfilerThreadMain, "main");
    runtime::ProfilerOptions options;
    options.hz = 4000;
    std::string error;
    REQUIRE_MESSAGE(runtime::profilerStart(options, &error), error);
    const ULONGLONG until = ::GetTickCount64() + 3000;
    unsigned loads = 0;
    while (::GetTickCount64() < until) {
        if (HMODULE m = ::LoadLibraryW(L"msftedit.dll")) {
            ::FreeLibrary(m);
            ++loads;
        }
    }
    runtime::ProfilerStopOptions stop;
    stop.functions = false;
    runtime::ProfilerResult result;
    REQUIRE_MESSAGE(runtime::profilerStop(stop, result, &error), error);
    runtime::unregisterProfilerThread();
    CHECK(loads > 0);
    CHECK(result.samples > 100);
}

#endif
