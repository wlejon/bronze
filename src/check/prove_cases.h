#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <semaphore>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace bronze::check {

// Which blocks of the code each case of a proof ran, for proving code again
// with one instruction changed: a case that did not run the instruction's
// block says of it what it said before. Set for the calling thread, around a
// proof of one proveCases.
struct CaseTrace {
    std::vector<std::set<std::string>> ran;
    std::string changed;  // empty: note what runs. Else: only the cases that ran this block
};
inline thread_local CaseTrace* caseTrace = nullptr;
inline thread_local std::set<std::string>* caseRan = nullptr;
inline std::string blockLabel(std::string_view function, std::string_view block) { return std::string(function) + "/" + std::string(block); }

// `prove(i, proof)` for each of `n` cases, on the cores this process has free:
// every caller takes its helpers from one count. The first failure ends it.
// `whole` joins what each case found.
template <typename Proof, typename Prove>
void proveCases(size_t n, Proof& whole, const Prove& prove) {
    static std::counting_semaphore<256> cores(std::clamp(int(std::thread::hardware_concurrency()) - 4, 1, 256));
    CaseTrace* const trace = caseTrace;
    const bool noting = trace && trace->changed.empty();
    if (noting) trace->ran.assign(n, {});
    std::vector<size_t> todo;
    for (size_t i = 0; i < n; ++i) {
        if (!trace || noting || trace->ran.size() != n || trace->ran[i].contains(trace->changed)) todo.push_back(i);
    }
    n = todo.size();
    std::vector<Proof> proofs(n);
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    const auto work = [&] {
        for (size_t i; !failed && (i = next++) < n;) {
            caseRan = noting ? &trace->ran[todo[i]] : nullptr;
            prove(todo[i], proofs[i]);
            caseRan = nullptr;
            if (!proofs[i].failure.empty()) failed = true;
        }
    };
    std::vector<std::thread> helpers;
    while (helpers.size() < 16 && helpers.size() + 1 < n && cores.try_acquire()) {
        helpers.emplace_back([&] {
            work();
            cores.release();
        });
    }
    work();
    for (std::thread& t : helpers) t.join();
    for (const Proof& p : proofs) whole.join(p);
    whole.proven = whole.failure.empty();
}

}  // namespace bronze::check
