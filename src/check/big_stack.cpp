#include "check/big_stack.h"

#include <exception>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace bronze::check {

namespace {

struct Job {
    const std::function<void()>* fn;
    std::exception_ptr error;
};

void runJob(Job& job) {
    try {
        (*job.fn)();
    } catch (...) {
        job.error = std::current_exception();
    }
}

#if defined(_WIN32)
unsigned __stdcall threadMain(void* p) {
    runJob(*static_cast<Job*>(p));
    return 0;
}
#else
void* threadMain(void* p) {
    runJob(*static_cast<Job*>(p));
    return nullptr;
}
#endif

}  // namespace

void runOnStack(std::size_t bytes, const std::function<void()>& fn) {
    Job job{&fn, nullptr};
#if defined(_WIN32)
    const uintptr_t h = _beginthreadex(nullptr, static_cast<unsigned>(bytes), &threadMain, &job,
                                       STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (h == 0) {
        fn();
        return;
    }
    WaitForSingleObject(reinterpret_cast<HANDLE>(h), INFINITE);
    CloseHandle(reinterpret_cast<HANDLE>(h));
#else
    pthread_attr_t attr;
    pthread_t thread;
    bool made = false;
    if (pthread_attr_init(&attr) == 0) {
        made = pthread_attr_setstacksize(&attr, bytes) == 0 && pthread_create(&thread, &attr, &threadMain, &job) == 0;
        pthread_attr_destroy(&attr);
    }
    if (!made) {
        fn();
        return;
    }
    pthread_join(thread, nullptr);
#endif
    if (job.error) std::rethrow_exception(job.error);
}

}  // namespace bronze::check
