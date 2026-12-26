// Threads that run one shared program and end together, as Workers of one
// script do, while others run on. An ending thread stops the program's builds.
// One cancelled so, for a loop that a surviving thread is in, must be asked for
// again: taken for one that cannot be made, it left that loop to be compiled
// from the interpreter's MIR, without what its IC sites had seen, for good.
//
// Asserted from the tier timeline, which says who built what, and not by time.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <brass/runtime/tier_timeline.hpp>

#include "eval/eval.h"

using brass::runtime::TierEvent;
using brass::runtime::TierEventKind;

namespace {

constexpr int kLoops = 10;

// kLoops functions, each a hot loop over objects: an entry each to build.
// `more()` is asked before each round of them whether to go on.
std::string program(int round) {
    std::string src = "const step = [];\n";
    for (int f = 0; f < kLoops; ++f) {
        const std::string n = std::to_string(f);
        src += "function endLoop" + n + "(seed) { const o = { a: seed, b: 2, c: 0.5 }; let s = 0;\n"
               "  for (let i = 0; i < 60000; i++) { o.a = (o.a * 3 + i + " + n + ") % 1000003; if (i & 1) o.b += o.c; s += o.a + o.b; }\n"
               "  return s; }\nstep.push(endLoop" + n + ");\n";
    }
    return src + "let turn = 0, sum = 0; while (more()) { ++turn; for (const f of step) sum += f(turn); }\n" +
           "globalThis.sum" + std::to_string(round) + " = sum;\n";
}

struct Loops {
    std::set<std::string> asked;     // an optimized entry was requested
    std::set<std::string> built;     // and built from the program's IL, or the whole function was,
                                     // which leaves its later calls no use for an entry
    std::set<std::string> fallback;  // compiled from the interpreter's MIR instead
    size_t cancelled = 0;
};

Loops readTimeline() {
    Loops out;
    for (const TierEvent& e : brass::runtime::tier_timeline_snapshot()) {
        if (e.name.find("endLoop") == std::string::npos) continue;
        // The program's thread asks; a worker plans an entry only once the
        // build from IL has been given up.
        if (e.kind == TierEventKind::OsrRequest) (e.on_worker ? out.fallback : out.asked).insert(e.name);
        if ((e.kind == TierEventKind::OsrCompile || e.kind == TierEventKind::Tier2Compile) && e.ok) out.built.insert(e.name);
        if (e.kind == TierEventKind::OsrCompile && !e.ok) ++out.cancelled;
    }
    return out;
}

// One run of the program by `staying` threads that go on until every loop is
// built, and `ending` that have run it too and end together the moment `asked`
// loops have been asked for, while those are being built.
Loops run(int round, int ending, int staying, size_t asked) {
    bronze::eval::EvalOptions opts;
    opts.shareAcrossThreads = true;
    opts.freedWithThreads = true;
    opts.filename = "ending" + std::to_string(round) + ".js";
    const std::string src = program(round);
    brass::runtime::clear_tier_timeline();

    std::atomic<int> ready{0}, ended{0}, failed{0};
    std::atomic<bool> leave{false}, done{false};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    auto body = [&](bool ends) {
        thread_local bool t_ends;
        t_ends = ends;
        bronze::embed::registerGlobal("more", bronze::embed::makeFunction(
            [&](bronze::Value, std::span<const bronze::Value>) -> bronze::Value {
                while (!t_ends && ready.load() < ending) std::this_thread::yield();
                return bronze::embed::fromBool(!t_ends && !done.load());
            }));
        auto c = bronze::eval::compileScript(src, opts);
        if (bronze::eval::runCompiledScript(std::move(c), opts).thrown) ++failed;
        if (ends) {
            ++ready;
            while (!leave.load()) std::this_thread::yield();   // all at once
        }
        bronze::eval::endThreadPrograms();
        if (ends) ++ended;
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < ending + staying; ++i) threads.emplace_back(body, i < ending);
    while (std::chrono::steady_clock::now() < deadline) {
        const Loops now = readTimeline();
        if (now.asked.size() >= asked) leave = true;
        if (ended.load() == ending && now.built.size() + now.fallback.size() >= kLoops) break;
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    leave = true;
    done = true;
    for (auto& t : threads) t.join();
    CHECK(failed.load() == 0);
    return readTimeline();
}

}  // namespace

TEST_CASE("threads of one program that end together leave the others' loops to be optimized") {
    bronze::eval::installDefaultDynamicHooks();
    brass::runtime::enable_tier_timeline(true);
    // Nobody ends: every loop is built from IL. (Else the rounds below say nothing.)
    const Loops calm = run(0, 0, 2, 1);
    CHECK(calm.built.size() == kLoops);
    CHECK(calm.fallback.empty());
    size_t cancelled = 0;
    for (int round = 1; round <= 12; ++round) {
        const Loops r = run(round, 4, 2, 1 + static_cast<size_t>(round) % 6);
        INFO("round " << round);
        CHECK(r.built.size() == kLoops);
        const std::string first = r.fallback.empty() ? "none" : *r.fallback.begin();
        CHECK_MESSAGE(r.fallback.empty(), "compiled from the interpreter's MIR for good: " << first);
        cancelled += r.cancelled;
    }
    MESSAGE("builds cancelled by a thread's end: " << cancelled);
    brass::runtime::enable_tier_timeline(false);
}
