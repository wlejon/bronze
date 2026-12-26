// What the debugger's checks tell without stopping anyone: which code ran
// (embed_coverage.h), what a line names and where that came from; and what
// keeps an object on the heap (embed_heap_report.h).

#include <doctest/doctest.h>

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_coverage.h"
#include "embed/embed_debug.h"
#include "embed/embed_gc.h"
#include "embed/embed_heap_report.h"
#include "eval/eval.h"
#include "runtime/gc.h"

namespace {

namespace embed = bronze::embed;
namespace debug = bronze::embed::debug;

struct Coverer : debug::Delegate {
    uint32_t script = 0;
    std::function<void(debug::Paused&)> onPause;

    Coverer() { REQUIRE(debug::attach(this)); }
    ~Coverer() override {
        debug::stopCoverage();
        debug::detach();
    }
    debug::Resume paused(debug::Paused& at) override {
        if (onPause) onPause(at);
        return debug::Resume::Continue;
    }
    void scriptLoaded(const debug::ScriptInfo& s) override {
        script = s.id;
        debug::coverScript(s.id);
    }
};

embed::CallResult run(const std::string& name, const std::string& source) {
    bronze::eval::installDefaultDynamicHooks();
    bronze::eval::EvalOptions options;
    options.filename = name;
    options.livesForProcess = true;
    return bronze::eval::evalScript(source, options);
}

const debug::FunctionRange* named(const std::vector<debug::FunctionRange>& all, const std::string& name) {
    const auto it = std::find_if(all.begin(), all.end(), [&](const debug::FunctionRange& f) { return f.name == name; });
    return it == all.end() ? nullptr : &*it;
}

bool lineReached(const std::string& file, uint32_t line) {
    for (const debug::FileCoverage& f : debug::coverage()) {
        if (f.file != file) continue;
        for (const debug::CoveredLine& l : f.lines) {
            if (l.line == line) return l.reached;
        }
    }
    FAIL("no statement on line " << line);
    return false;
}

}  // namespace

TEST_CASE("coverage: lines and functions that ran, reset and stopped") {
    bronze::ShadowStackFrame frame;
    Coverer c;
    const std::string used = "function used(n) {\n  if (n > 1) {\n    return 1;\n  }\n  return 0;\n}";
    const std::string unused = "function unused() {\n  return 2;\n}";
    const std::string source = used + "\n" + unused + "\nused(0);\n";
    CHECK(!run("coverage.js", source).thrown);

    CHECK(lineReached("coverage.js", 2));
    CHECK(!lineReached("coverage.js", 3));
    CHECK(lineReached("coverage.js", 5));
    CHECK(!lineReached("coverage.js", 8));

    REQUIRE(debug::coveredScripts() == std::vector<uint32_t>{c.script});
    std::vector<debug::FunctionRange> functions = debug::functionCoverage(c.script);
    REQUIRE(functions.size() == 3);
    CHECK(functions[0].reached);
    CHECK(functions[0].end == source.size());
    const debug::FunctionRange* f = named(functions, "used");
    REQUIRE(f != nullptr);
    CHECK(f->reached);
    CHECK(source.substr(f->begin, f->end - f->begin) == used);
    f = named(functions, "unused");
    REQUIRE(f != nullptr);
    CHECK(!f->reached);
    CHECK(source.substr(f->begin, f->end - f->begin) == unused);

    debug::resetCoverage();
    functions = debug::functionCoverage(c.script);
    f = named(functions, "used");
    REQUIRE(f != nullptr);
    CHECK(!f->reached);

    debug::stopCoverage();
    CHECK(debug::functionCoverage(c.script).empty());
    CHECK(debug::coveredScripts().empty());
}

TEST_CASE("debugger: what a line names, and where that was written") {
    bronze::ShadowStackFrame frame;
    Coverer c;
    int stops = 0;
    c.onPause = [&](debug::Paused& p) {
        ++stops;
        const std::vector<std::string> names = p.mentioned(0);
        CHECK(std::find(names.begin(), names.end(), "speed") != names.end());
        const std::optional<debug::Location> at = p.writtenAt(0, "speed");
        REQUIRE(at.has_value());
        CHECK(at->line == 3);
        CHECK(!p.writtenAt(0, "nothing").has_value());
    };
    debug::BreakpointSpec spec;
    spec.file = "origin.js";
    spec.line = 4;
    debug::setBreakpoint(spec);
    run("origin.js",
        "function move(player) {\n"
        "  let far = 1;\n"
        "  const speed = player.velocty;\n"
        "  far += speed;\n"
        "  return far;\n"
        "}\n"
        "move({ velocity: 3 });\n");
    CHECK(stops == 1);
}

TEST_CASE("heap report: the path that keeps an object names its properties") {
    bronze::ShadowStackFrame frame;
    CHECK(!run("heap-before.js", "globalThis.__heapCache = { list: [] };").thrown);
    const embed::HeapCensus before = embed::heapCensus();
    CHECK(!run("heap-after.js",
               "class HeapReportKept { constructor() { this.x = 1; } }\n"
               "for (let i = 0; i < 4; i++) globalThis.__heapCache.list.push(new HeapReportKept());\n"
               "0;")
               .thrown);
    const embed::HeapReport report = embed::heapReport(&before, 10000);
    const auto it = std::find_if(report.groups.begin(), report.groups.end(), [](const embed::HeapGroup& g) {
        return g.name.find("HeapReportKept") != std::string::npos && g.addedCount == 4;
    });
    REQUIRE(it != report.groups.end());
    const std::string path = embed::formatHeapPath(it->path);
    INFO(path);
    CHECK(path.find(".__heapCache") != std::string::npos);
    CHECK(path.find(".list") != std::string::npos);
    run("heap-end.js", "delete globalThis.__heapCache;");
}

TEST_CASE("heap snapshot: a reference says what holds it") {
    bronze::ShadowStackFrame frame;
    CHECK(!run("heap-names.js",
               "class NamedThing {}\n"
               "const at = globalThis.__named = {};\n"
               "for (let i = 0; i < 12; i++) at['pad' + i] = i;\n"
               "at.far = new NamedThing();\n"
               "at['a b'] = new NamedThing();\n"
               "at.list = [1, 'x', new NamedThing()];\n"
               "at.map = new Map([['key', new NamedThing()], [{}, new NamedThing()], [new NamedThing(), 1]]);\n"
               "at.set = new Set([new NamedThing()]);\n"
               "at.call = (() => { const kept = new NamedThing(); return () => kept; })();\n"
               "at.table = {};\n"
               "for (let i = 0; i < 2000; i++) at.table['k' + i] = i;\n"
               "delete at.table.k5;\n"
               "at.table.last = new NamedThing();\n"
               "0;")
               .thrown);
    embed::HeapSnapshot s;
    REQUIRE(embed::captureHeapSnapshot(s, true));
    std::vector<std::string> said;
    int captured = 0;
    for (const embed::HeapSnapshotEdge& e : s.edges) {
        if (s.nodes[e.dst].kindName != "NamedThing") continue;
        if (e.via == embed::HeapVia::Captured) ++captured;
        else said.push_back(embed::heapReferenceText(s, e));
    }
    std::sort(said.begin(), said.end());
    const std::vector<std::string> expected = {".far",        ".get(\"key\")", ".get(...)",       ".last",
                                               "[\"a b\"]",   "[2]",           "a key of it",     "a member of it"};
    CHECK(said == expected);
    CHECK(captured == 1);
    run("heap-names-end.js", "delete globalThis.__named;");
}
