#include "runtime/background_task.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <brass/runtime/compile_pool.hpp>

#include "runtime/atomics_wait.h"
#include "runtime/exception.h"
#include "runtime/heap.h"
#include "runtime/realm.h"
#include "runtime/rt_state.h"

namespace bronze::runtime {

namespace {

// Where the workers leave the numbers of the tasks they have run. It outlives
// the thread that owns it for as long as one of them has a task of its.
struct Mailbox {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<uint64_t> done;
    std::atomic<bool> ready{false};
    bool closed = false;
};

struct Started {
    uint64_t id;
    std::shared_ptr<BackgroundTask> task;
    Value held;
    uint32_t realm;
};

struct ThreadTasks {
    std::shared_ptr<Mailbox> box;
    std::vector<Started> started;
    uint64_t nextId = 1;
    bool rootsRegistered = false;

    ~ThreadTasks() {
        if (!box) return;
        std::lock_guard<std::mutex> lock(box->mu);
        box->closed = true;
    }
};
thread_local ThreadTasks t_tasks;

const char kPoolOwner = 0;
constexpr uint8_t kPriority = 128;

void runOnWorker(const std::shared_ptr<Mailbox>& box, uint64_t id, BackgroundTask& task,
                 const std::function<void()>& wake) {
    task.run();
    {
        std::lock_guard<std::mutex> lock(box->mu);
        if (box->closed) return;
        box->done.push_back(id);
        box->ready.store(true, std::memory_order_release);
    }
    box->cv.notify_all();
    if (wake) wake();
}

}  // namespace

void rtStartBackgroundTask(std::unique_ptr<BackgroundTask> task, Value held) {
    Heap& heap = rtHeap();
    ThreadTasks& tasks = t_tasks;
    if (!tasks.rootsRegistered) {
        tasks.rootsRegistered = true;
        heap.add_root_source([](const Heap::RootVisitor& visit) {
            for (Started& started : t_tasks.started) visit(started.held);
        });
    }
    if (!tasks.box) tasks.box = std::make_shared<Mailbox>();
    const uint64_t id = tasks.nextId++;
    std::shared_ptr<BackgroundTask> shared = std::move(task);
    tasks.started.push_back({id, shared, held, rtCurrentRealmSlot()});
    auto job = [box = tasks.box, id, shared, wake = rtAsyncWaker()] { runOnWorker(box, id, *shared, wake); };
    // The pool refuses work once the process is ending; the task is run here.
    if (!brass::runtime::CompilePool::shared().submit(&kPoolOwner, kPriority, job)) job();
}

bool rtBackgroundTaskReady() noexcept {
    const ThreadTasks& tasks = t_tasks;
    return tasks.box && tasks.box->ready.load(std::memory_order_acquire);
}

bool rtBackgroundTasksHoldDrain() {
    return !t_tasks.started.empty() && !brass::runtime::process_exiting() && !rtAsyncWaker();
}

void rtWaitForBackgroundTask(double ms) {
    const std::shared_ptr<Mailbox> box = t_tasks.box;
    if (!box || t_tasks.started.empty() || brass::runtime::process_exiting()) return;
    std::unique_lock<std::mutex> lock(box->mu);
    const auto arrived = [&] { return !box->done.empty(); };
    if (std::isinf(ms)) {
        box->cv.wait(lock, arrived);
    } else {
        box->cv.wait_for(lock, std::chrono::duration<double, std::milli>(ms > 0 ? ms : 0), arrived);
    }
}

void rtFinishBackgroundTasks() {
    const std::shared_ptr<Mailbox> box = t_tasks.box;
    if (!box) return;
    std::vector<uint64_t> done;
    {
        std::lock_guard<std::mutex> lock(box->mu);
        done.swap(box->done);
        box->ready.store(false, std::memory_order_release);
    }
    for (const uint64_t id : done) {
        ShadowStackFrame frame;
        std::vector<Started>& started = t_tasks.started;
        size_t at = 0;
        while (at < started.size() && started[at].id != id) ++at;
        if (at == started.size()) continue;
        const std::shared_ptr<BackgroundTask> task = started[at].task;
        const uint32_t realm = started[at].realm;
        Rooted<Value> held{started[at].held};
        started.erase(started.begin() + static_cast<std::ptrdiff_t>(at));

        CalleeRealmScope scope(realm);
        if (scope.dead()) continue;
        Value caught;
        if (rtTryCatch([&] { task->finish(held); }, caught)) {
            Rooted<Value> thrown{caught};
            const std::string text = rtUncaughtText(thrown.get());
            std::fflush(stdout);
            std::fprintf(stderr, "%s in a background task\n", text.c_str());
            std::fflush(stderr);
        }
    }
}

}  // namespace bronze::runtime
