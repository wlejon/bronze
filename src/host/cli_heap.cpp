#include "host/cli_heap.h"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "embed/embed_heap_report.h"
#include "embed/embed_object_builder.h"

namespace bronze::host {

namespace {

constexpr size_t kDefaultLimit = 20;
constexpr double kMostRuns = 100000;

// A count given as an argument or an option; `otherwise` for undefined.
size_t countOf(embed::Value v, size_t otherwise, const char* what) {
    if (embed::isUndefined(v)) return otherwise;
    const double n = embed::isNumber(v) ? embed::toDouble(v) : -1;
    if (!(n >= 0 && n <= kMostRuns)) embed::throwRangeError(std::string(what) + " must be a number from 0 to 100000");
    return static_cast<size_t>(n);
}

embed::Value argument(std::span<const embed::Value> args, size_t i) {
    return i < args.size() ? args[i] : embed::undefined();
}

embed::Value toJs(const embed::HeapReport& report, bool compared) {
    embed::ArrayBuilder groups(report.groups.size());
    for (size_t i = 0; i < report.groups.size(); ++i) {
        const embed::HeapGroup& g = report.groups[i];
        embed::ObjectBuilder o;
        o.set("name", g.name);
        o.set("count", static_cast<double>(g.count));
        o.set("bytes", static_cast<double>(g.bytes));
        if (compared) {
            o.set("addedCount", static_cast<double>(g.addedCount));
            o.set("addedBytes", static_cast<double>(g.addedBytes));
        }
        o.set("path", embed::formatHeapPath(g.path));
        groups.set(static_cast<uint32_t>(i), o.build());
    }
    embed::ArrayBuilder largest(report.largest.size());
    for (size_t i = 0; i < report.largest.size(); ++i) {
        const embed::HeapHolder& h = report.largest[i];
        embed::ObjectBuilder o;
        o.set("name", h.name);
        o.set("retainedBytes", static_cast<double>(h.retainedBytes));
        o.set("path", embed::formatHeapPath(h.path));
        largest.set(static_cast<uint32_t>(i), o.build());
    }
    embed::ObjectBuilder out;
    out.set("objects", static_cast<double>(report.objects));
    out.set("bytes", static_cast<double>(report.bytes));
    if (compared) {
        out.set("addedObjects", static_cast<double>(report.addedObjects));
        out.set("addedBytes", static_cast<double>(report.addedBytes));
    }
    out.set("groups", groups.build());
    out.set("largest", largest.build());
    out.set("text", embed::formatHeapReport(report, compared));
    return out.build();
}

// Censuses hold no Values, so a mark is only a place in this list.
std::vector<embed::HeapCensus>& marks() {
    thread_local std::vector<embed::HeapCensus> list;
    return list;
}

void runOnce(const embed::Persistent& fn) {
    const embed::CallResult r = embed::call(fn.get(), embed::undefined(), {});
    if (r.thrown) embed::throwValue(r.value);
    // What an async function has left to do is part of its run.
    embed::drainMicrotasks();
}

embed::Value leaks(std::span<const embed::Value> args) {
    if (!embed::isFunction(argument(args, 0))) embed::throwTypeError("Bronze.heap.leaks: expected a function");
    const embed::Persistent fn(args[0]);
    size_t warmup = 3;
    size_t runs = 10;
    size_t limit = kDefaultLimit;
    if (embed::isObject(argument(args, 1))) {
        const embed::Persistent options(args[1]);
        warmup = countOf(embed::getProperty(options.get(), "warmup"), warmup, "Bronze.heap.leaks: warmup");
        runs = countOf(embed::getProperty(options.get(), "runs"), runs, "Bronze.heap.leaks: runs");
        limit = countOf(embed::getProperty(options.get(), "limit"), limit, "Bronze.heap.leaks: limit");
    }
    if (runs == 0) embed::throwRangeError("Bronze.heap.leaks: runs must be at least 1");

    // What the first runs make and keep, caches and the like, is not a leak.
    for (size_t i = 0; i < warmup; ++i) runOnce(fn);
    const embed::HeapCensus before = embed::heapCensus();
    for (size_t i = 0; i < runs; ++i) runOnce(fn);
    embed::HeapReport report = embed::heapReport(&before, SIZE_MAX);

    // What there is one more of for every run; a buffer that grew once is not.
    std::vector<embed::HeapGroup> kept;
    for (embed::HeapGroup& g : report.groups) {
        if (g.addedCount >= static_cast<int64_t>(runs) && kept.size() < limit) kept.push_back(std::move(g));
    }
    report.groups = std::move(kept);
    return toJs(report, true);
}

}  // namespace

embed::Value buildHeapNamespace() {
    embed::ObjectBuilder h;
    h.def("report", 0, [](embed::Value, std::span<const embed::Value> args) -> embed::Value {
        const size_t limit = countOf(argument(args, 0), kDefaultLimit, "Bronze.heap.report: limit");
        return toJs(embed::heapReport(nullptr, limit), false);
    });
    h.def("mark", 0, [](embed::Value, std::span<const embed::Value>) -> embed::Value {
        marks().push_back(embed::heapCensus());
        return embed::fromDouble(static_cast<double>(marks().size()));
    });
    h.def("since", 1, [](embed::Value, std::span<const embed::Value> args) -> embed::Value {
        const size_t mark = countOf(argument(args, 0), 0, "Bronze.heap.since: mark");
        if (mark == 0 || mark > marks().size()) {
            embed::throwRangeError("Bronze.heap.since: expected what Bronze.heap.mark() returned");
        }
        const size_t limit = countOf(argument(args, 1), kDefaultLimit, "Bronze.heap.since: limit");
        return toJs(embed::heapReport(&marks()[mark - 1], limit), true);
    });
    h.def("leaks", 1, [](embed::Value, std::span<const embed::Value> args) -> embed::Value { return leaks(args); });
    return embed::freeze(h.build());
}

}  // namespace bronze::host
