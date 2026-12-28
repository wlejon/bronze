#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <semaphore>
#include <thread>
#include <vector>

namespace bronze::check {

// `prove(i, proof)` for each of `n` cases, on the cores this process has free:
// every caller takes its helpers from one count. The first failure ends it.
// `whole` joins what each case found.
template <typename Proof, typename Prove>
void proveCases(size_t n, Proof& whole, const Prove& prove) {
    static std::counting_semaphore<256> cores(std::clamp(int(std::thread::hardware_concurrency()) - 4, 1, 256));
    std::vector<Proof> proofs(n);
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    const auto work = [&] {
        for (size_t i; !failed && (i = next++) < n;) {
            prove(i, proofs[i]);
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
