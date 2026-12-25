#pragma once

#include <memory>

#include "runtime/gc.h"
#include "runtime/value.h"

// Work a builtin does off the thread that asked for it (WebAssembly.compile):
// run() on a compile thread, then finish() back on the asking thread, in the
// realm that was current at the start, between two jobs of the microtask
// drain. A host with an event loop is woken through the callback
// Atomics.waitAsync uses (atomics_wait.h); a thread without one waits for its
// tasks at the end of its drain, so a batch program does not end under them.

namespace bronze::runtime {

class BackgroundTask {
public:
    virtual ~BackgroundTask() = default;
    // On another thread. Neither it nor the destructor touches a JS heap.
    virtual void run() = 0;
    // On the thread that started the task. `held` is the value given then.
    virtual void finish(Rooted<Value>& held) = 0;
};

void rtStartBackgroundTask(std::unique_ptr<BackgroundTask> task, Value held);

// Of the calling thread: whether a task has run and waits for its finish(),
// and whether the drain has to wait for the ones that have not, because no
// host is woken for them.
bool rtBackgroundTaskReady() noexcept;
bool rtBackgroundTasksHoldDrain();

// Waits up to `ms` (forever for infinity) for a task to be ready.
void rtWaitForBackgroundTask(double ms);
// Finishes every task that is ready.
void rtFinishBackgroundTasks();

}  // namespace bronze::runtime
