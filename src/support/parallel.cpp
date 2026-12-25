#include "support/parallel.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <memory>
#include <numeric>
#include <thread>

namespace bronze {

namespace {

thread_local bool tInPoolWorker = false;
// Set on a background thread: what lowers a thread (makeThreadBackground).
thread_local void (*tLower)() noexcept = nullptr;

size_t defaultCompileThreads() {
    if (const char* env = std::getenv("BRO_COMPILE_JOBS"); env != nullptr && *env != '\0') {
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end != env && parsed > 0) {
            return std::clamp<size_t>(static_cast<size_t>(parsed), 1, 64);
        }
    }
    const unsigned hw = std::thread::hardware_concurrency();
    const size_t avail = hw > 0 ? static_cast<size_t>(hw) : 1;
    return std::min<size_t>(4, avail);
}

// Persistent bounded worker pool for parallelForEach. Allocated intentionally
// on the heap so process teardown never races with sleeping workers.
//
// A pool serves one run at a time, and a run may take seconds (a background
// build of a large unit), so a run never waits for another: it has an idle
// pool, a new one while there are fewer than kMostPools, or else the calling
// thread alone. A background thread's pools are its kind's own.
class PersistentPool {
public:
    explicit PersistentPool(void (*lower)() noexcept) : lower_(lower) {}

    static void runOnIdle(size_t workers, const std::function<void()>& task) {
        PersistentPool* pool = workers > 1 && !tInPoolWorker ? take() : nullptr;
        if (!pool) {
            task();
            return;
        }
        struct Return {
            PersistentPool* pool;
            ~Return() {
                std::lock_guard<std::mutex> lock(pools().mutex);
                pool->taken_ = false;
            }
        } back{pool};
        pool->run(workers, task);
    }

private:
    static constexpr std::ptrdiff_t kMostPools = 4;  // of each kind
    struct Pools {
        std::mutex mutex;
        std::vector<PersistentPool*> all;
    };
    static Pools& pools() {
        static auto* p = new Pools();
        return *p;
    }
    static PersistentPool* take() {
        Pools& p = pools();
        std::lock_guard<std::mutex> lock(p.mutex);
        for (PersistentPool* pool : p.all) {
            if (!pool->taken_ && pool->lower_ == tLower) {
                pool->taken_ = true;
                return pool;
            }
        }
        const auto same = [](const PersistentPool* pool) { return pool->lower_ == tLower; };
        if (std::count_if(p.all.begin(), p.all.end(), same) >= kMostPools) return nullptr;
        p.all.push_back(new PersistentPool(tLower));
        p.all.back()->taken_ = true;
        return p.all.back();
    }

    void run(size_t workers, const std::function<void()>& task) {
        const size_t needHelpers = workers - 1;
        ensureWorkers(needHelpers);
        const size_t active = std::min(needHelpers, workerCount_);
        if (active == 0) {
            task();
            return;
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            currentTask_ = &task;
            activeWorkers_ = active;
            remainingWorkers_ = active;
            ++generation_;
        }
        cvStart_.notify_all();
        task();
        {
            std::unique_lock<std::mutex> lock(stateMutex_);
            cvDone_.wait(lock, [&] { return remainingWorkers_ == 0; });
            currentTask_ = nullptr;
            activeWorkers_ = 0;
        }
    }

    void ensureWorkers(size_t needed) {
        const uint64_t initGen = generation_;
        while (workerCount_ < needed) {
            const size_t idx = workerCount_;
            std::thread t([this, idx, initGen] { workerLoop(idx, initGen); });
            t.detach();
            ++workerCount_;
        }
    }

    void workerLoop(size_t idx, uint64_t seenGen) {
        tInPoolWorker = true;
        if (lower_) makeThreadBackground(lower_);
        for (;;) {
            const std::function<void()>* task = nullptr;
            {
                std::unique_lock<std::mutex> lock(stateMutex_);
                cvStart_.wait(lock, [&] { return generation_ != seenGen; });
                seenGen = generation_;
                if (idx < activeWorkers_) task = currentTask_;
            }
            if (!task) continue;
            (*task)();
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                if (--remainingWorkers_ == 0) cvDone_.notify_one();
            }
        }
    }

    void (*const lower_)() noexcept;
    bool taken_ = false;  // under pools().mutex
    std::mutex stateMutex_;
    std::condition_variable cvStart_;
    std::condition_variable cvDone_;
    size_t workerCount_ = 0;
    const std::function<void()>* currentTask_ = nullptr;
    size_t activeWorkers_ = 0;
    size_t remainingWorkers_ = 0;
    uint64_t generation_ = 0;
};

}  // namespace

void makeThreadBackground(void (*lower)() noexcept) noexcept {
    tLower = lower;
    lower();
}

size_t threadsForWork(size_t requested, size_t items, size_t totalWeight, size_t minWeightPerThread) {
    size_t threads = requested != 0 ? requested : defaultCompileThreads();
    if (minWeightPerThread != 0) threads = std::min(threads, std::max<size_t>(1, totalWeight / minWeightPerThread));
    return std::max<size_t>(1, std::min(threads, items));
}

std::vector<size_t> heaviestFirst(const std::vector<size_t>& weights) {
    std::vector<size_t> order(weights.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return weights[a] > weights[b]; });
    return order;
}

void parallelForEach(const std::vector<size_t>& order, size_t threads, const std::function<void(size_t)>& body) {
    if (threads <= 1 || order.size() <= 1 || tInPoolWorker) {
        for (size_t i : order) body(i);
        return;
    }
    std::atomic<size_t> next{0};
    std::vector<std::exception_ptr> errors(order.size());
    const std::function<void()> worker = [&] {
        for (size_t k = next.fetch_add(1, std::memory_order_relaxed); k < order.size();
             k = next.fetch_add(1, std::memory_order_relaxed)) {
            try {
                body(order[k]);
            } catch (...) {
                errors[k] = std::current_exception();
            }
        }
    };
    const size_t workers = std::min(threads, order.size());
    PersistentPool::runOnIdle(workers, worker);
    size_t first = order.size();
    for (size_t k = 0; k < order.size(); ++k) {
        if (errors[k] && (first == order.size() || order[k] < order[first])) first = k;
    }
    if (first != order.size()) std::rethrow_exception(errors[first]);
}

TaskPool::TaskPool(size_t threads) {
    if (threads <= 1) return;
    threads_.reserve(threads);
    for (size_t t = 0; t < threads; ++t) {
        threads_.emplace_back([this, lower = tLower] {
            if (lower) makeThreadBackground(lower);
            work();
        });
    }
}

TaskPool::~TaskPool() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_all();
    for (std::thread& t : threads_) t.join();
}

void TaskPool::submit(std::function<void()> task) {
    if (threads_.empty()) {
        task();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(std::move(task));
    }
    ready_.notify_one();
}

void TaskPool::work() {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) return;
            task = std::move(queue_.front());
            queue_.pop_front();
        }
        task();
    }
}

}  // namespace bronze
