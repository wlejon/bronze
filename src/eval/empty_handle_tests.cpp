// What a handle that holds nothing costs: nothing. A host's thread_local ones
// are constructed on every thread of the process, script or no script.

#include <doctest/doctest.h>

#include <memory>
#include <thread>
#include <utility>

#include "embed/embed.h"
#include "runtime/rt_state.h"

namespace embed = bronze::embed;

TEST_CASE("an empty handle does not make the thread's heap, and one given a value roots it") {
    bool before = true, whileEmpty = true, kept = false, emptied = false;
    std::thread([&] {
        const auto heap = [] { return bronze::runtime::rt_detail::t_threadHeap != nullptr; };
        before = heap();
        embed::Persistent a;
        embed::Persistent b(a);
        embed::Persistent c(std::move(a));
        a = c;
        b = std::move(c);
        b.set(embed::undefined());
        whileEmpty = heap() || !b.get().isUndefined();

        b.set(embed::fromUtf8("a string long enough to live in the heap"));
        a = b;
        embed::collectGarbage();
        kept = embed::toUtf8(b.get()) == "a string long enough to live in the heap" &&
               embed::toUtf8(a.get()) == embed::toUtf8(b.get());
        b = embed::Persistent();
        a.set(embed::undefined());
        emptied = a.get().isUndefined() && b.get().isUndefined();
    }).join();
    CHECK_FALSE(before);
    CHECK_FALSE(whileEmpty);
    CHECK(kept);
    CHECK(emptied);
}

TEST_CASE("a handle destroyed on a thread that has none, as when a process is closed from outside, touches nothing") {
    auto held = std::make_unique<embed::Persistent>(embed::fromUtf8("held by this thread"));
    auto kept = std::make_unique<embed::Persistent>(embed::fromUtf8("kept by this thread"));
    bool empty = false;
    std::thread([&] {
        empty = held->get().isUndefined();
        held->set(embed::fromUtf8("not there"));
        held.reset();
    }).join();
    CHECK(empty);
    CHECK(embed::toUtf8(kept->get()) == "kept by this thread");
}
