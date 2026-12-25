// The debugger (embed/embed_debug.h) over scripts the evaluator compiles while
// it is attached: where they stop, what is seen there, and what is changed.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <ostream>
#include <string>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_debug.h"
#include "eval/eval.h"
#include "runtime/gc.h"

namespace {

namespace embed = bronze::embed;
namespace debug = bronze::embed::debug;
using debug::PauseReason;
using debug::Resume;

struct Watcher : debug::Delegate {
    std::function<Resume(debug::Paused&)> onPause;
    int stops = 0;
    std::vector<std::string> log;

    Watcher() { REQUIRE(debug::attach(this)); }
    ~Watcher() override { debug::detach(); }

    Resume paused(debug::Paused& at) override {
        ++stops;
        return onPause ? onPause(at) : Resume::Continue;
    }
    void logged(uint32_t, const debug::Location&, const std::string& text) override { log.push_back(text); }
};

embed::CallResult run(const std::string& name, const std::string& source) {
    bronze::eval::installDefaultDynamicHooks();
    bronze::eval::EvalOptions options;
    options.filename = name;
    options.livesForProcess = true;
    return bronze::eval::evalScript(source, options);
}

debug::BreakpointSpec at(const std::string& file, uint32_t line) {
    debug::BreakpointSpec spec;
    spec.file = file;
    spec.line = line;
    return spec;
}

double number(const embed::CallResult& r) {
    CHECK(!r.thrown);
    return embed::toDouble(r.value);
}

const char* const kSum =
    "function add(a, b) {\n"            // 1
    "  const c = a + b;\n"              // 2
    "  return c;\n"                     // 3
    "}\n"                               // 4
    "let total = 0;\n"                  // 5
    "for (let i = 0; i < 3; i++) {\n"   // 6
    "  total += add(total, i);\n"       // 7
    "}\n"                               // 8
    "total;\n";                         // 9

}  // namespace

TEST_CASE("debugger: a script compiled with none attached is not debugged") {
    bronze::ShadowStackFrame frame;
    const size_t before = debug::scripts().size();
    CHECK(number(run("plain.js", kSum)) == 4);
    CHECK(debug::scripts().size() == before);
}

TEST_CASE("debugger: a conditional breakpoint, then steps over and out") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    debug::BreakpointSpec spec = at("steps.js", 2);
    spec.condition = "b === 2";
    const uint32_t id = debug::setBreakpoint(spec);
    std::vector<uint32_t> lines;
    w.onPause = [&](debug::Paused& p) {
        REQUIRE(!p.frames().empty());
        lines.push_back(p.frames()[0].location.line);
        switch (lines.size()) {
            case 1:
                CHECK(p.reason() == PauseReason::Breakpoint);
                CHECK(p.breakpoints() == std::vector<uint32_t>{id});
                REQUIRE(p.frames().size() == 2);
                CHECK(p.frames()[0].function == "add");
                CHECK(p.frames()[1].function == "");
                CHECK(p.frames()[1].location.line == 7);
                CHECK(number(p.evaluate("a + b")) == 3);
                CHECK(number(p.evaluate("total", 1)) == 1);
                CHECK(p.evaluate("nothing.here").thrown);
                return Resume::StepOver;
            case 2:
                CHECK(p.reason() == PauseReason::Step);
                CHECK(number(p.evaluate("c")) == 3);
                return Resume::StepOut;
            default:
                CHECK(p.frames().size() == 1);
                return Resume::Continue;
        }
    };
    CHECK(number(run("steps.js", kSum)) == 4);
    CHECK(lines == std::vector<uint32_t>{2, 3, 6});
    const debug::BreakpointStatus status = debug::breakpointStatus(id);
    CHECK(status.verified);
    CHECK(status.location.line == 2);
    CHECK(status.hits == 1);
}

TEST_CASE("debugger: step in, and a breakpoint on a function by name") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    debug::setBreakpoint(at("into.js", 7));
    std::vector<std::string> functions;
    w.onPause = [&](debug::Paused& p) {
        functions.push_back(p.frames()[0].function);
        return functions.size() == 1 ? Resume::StepIn : Resume::Continue;
    };
    CHECK(number(run("into.js", kSum)) == 4);
    REQUIRE(functions.size() == 4);
    CHECK(functions[0] == "");
    CHECK(functions[1] == "add");

    debug::BreakpointSpec entry;
    entry.function = "add";
    entry.ignore = 1;
    const uint32_t id = debug::setBreakpoint(entry);
    CHECK(number(run("entry.js", kSum)) == 4);
    CHECK(debug::breakpointStatus(id).hits == 2);
}

TEST_CASE("debugger: variables are seen and set") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    debug::setBreakpoint(at("set.js", 3));
    w.onPause = [&](debug::Paused& p) {
        const std::vector<debug::Scope> scopes = p.scopes(0);
        REQUIRE(!scopes.empty());
        CHECK(scopes[0].kind == bronze::DebugScope::Kind::Function);
        std::string seen;
        for (const debug::Variable& v : p.variables(0, 0)) {
            seen += v.name + "=" + debug::describe(v.value.get()) + (v.constant ? "! " : " ");
        }
        CHECK(seen.find("x=5 ") != std::string::npos);
        CHECK(seen.find("k='text'! ") != std::string::npos);
        CHECK(p.setVariable(0, 0, "k", embed::fromDouble(1)).thrown);
        CHECK(number(p.setVariable(0, 0, "x", embed::fromDouble(20))) == 20);
        CHECK(number(p.evaluate("x += 1")) == 21);
        return Resume::Continue;
    };
    CHECK(number(run("set.js",
                     "function f(x) {\n"
                     "  const k = 'text';\n"
                     "  return x + k.length;\n"
                     "}\n"
                     "f(5);\n")) == 25);
    CHECK(w.stops == 1);
}

TEST_CASE("debugger: patterns assign the frame's variables, and await reads a settled promise") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    debug::setBreakpoint(at("patterns.js", 6));
    w.onPause = [&](debug::Paused& p) {
        CHECK(!p.evaluate("[a, b] = [b, a]").thrown);
        CHECK(number(p.evaluate("a * 10 + b")) == 21);
        CHECK(!p.evaluate("({ a, k: b = 7, ...rest } = { a: 5, z: 1 })").thrown);
        CHECK(number(p.evaluate("a * 100 + b * 10 + rest.z")) == 571);
        CHECK(!p.evaluate("[a, ...rest] = [3, 4, 5]").thrown);
        CHECK(number(p.evaluate("a * 10 + rest.length")) == 32);

        CHECK(number(p.evaluate("await done")) == 9);
        CHECK(number(p.evaluate("(await (done)) + await 1")) == 10);
        CHECK(number(p.evaluate("const r = await done\nr + a")) == 12);
        CHECK(p.evaluate("await pending").thrown);
        CHECK(p.evaluate("await failed").thrown);
        return Resume::Continue;
    };
    CHECK(number(run("patterns.js",
                     "function f(a, b) {\n"                              // 1
                     "  let rest = null;\n"                              // 2
                     "  const done = Promise.resolve(9);\n"              // 3
                     "  const pending = new Promise(() => {});\n"        // 4
                     "  const failed = Promise.reject(new Error('x'));\n"  // 5
                     "  failed.catch(() => {});\n"                       // 6
                     "  return a + rest.length + (done === pending ? 1 : 0);\n"
                     "}\n"
                     "f(1, 2);\n")) == 5);
    CHECK(w.stops == 1);
}

TEST_CASE("debugger: a line's records and logs stop nothing") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    debug::BreakpointSpec record = at("record.js", 2);
    record.record = true;
    const uint32_t own = debug::setBreakpoint(record);
    record.line = 3;
    record.expressions = {"c * 2"};
    record.maxRows = 2;
    const uint32_t asked = debug::setBreakpoint(record);
    debug::BreakpointSpec log = at("record.js", 3);
    log.logMessage = "sum {a + b}";
    debug::setBreakpoint(log);

    CHECK(number(run("record.js", kSum)) == 4);
    CHECK(w.stops == 0);
    CHECK(w.log == std::vector<std::string>{"sum 0", "sum 1", "sum 3"});

    const std::optional<debug::RecordTable> table = debug::recordTable(own);
    REQUIRE(table.has_value());
    CHECK(table->columns == std::vector<std::string>{"a", "b", "c after"});
    REQUIRE(table->rows.size() == 3);
    CHECK(table->rows[0] == std::vector<std::string>{"0", "0", "0"});
    CHECK(table->rows[2] == std::vector<std::string>{"1", "2", "3"});
    CHECK(debug::formatTable(*table) ==
          "#  a  b  c after\n"
          "1  0  0  0\n"
          "2  0  1  1\n"
          "3  1  2  3\n");

    const std::optional<debug::RecordTable> two = debug::recordTable(asked);
    REQUIRE(two.has_value());
    CHECK(two->rows == std::vector<std::vector<std::string>>{{"0"}, {"2"}});
    CHECK(two->dropped == 1);
}

TEST_CASE("debugger: the async functions that wait are on the stack, and a step reaches them") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    debug::setBreakpoint(at("async.js", 3));
    std::vector<uint32_t> lines;
    w.onPause = [&](debug::Paused& p) {
        lines.push_back(p.frames()[0].location.line);
        if (lines.size() == 1) {
            REQUIRE(p.frames().size() >= 2);
            CHECK(p.frames()[0].function == "leaf");
            CHECK(!p.frames()[0].waiting);
            CHECK(p.frames()[1].function == "middle");
            CHECK(p.frames()[1].waiting);
            CHECK(p.frames()[1].location.line == 6);
            return Resume::StepOver;
        }
        CHECK(p.frames()[0].function == "middle");
        CHECK(number(p.evaluate("r")) == 4);
        return Resume::Continue;
    };
    CHECK(!run("async.js",
               "async function leaf(n) {\n"
               "  await null;\n"
               "  return n + 1;\n"
               "}\n"
               "async function middle(n) {\n"
               "  const r = await leaf(n);\n"
               "  return r * 2;\n"
               "}\n"
               "middle(3);\n")
               .thrown);
    embed::drainMicrotasks();
    CHECK(lines == std::vector<uint32_t>{3, 7});
}

TEST_CASE("debugger: exceptions, all of them or those nothing catches") {
    bronze::ShadowStackFrame frame;
    const std::string source =
        "function fail(m) {\n"
        "  throw new Error(m);\n"
        "}\n"
        "try { fail('first'); } catch (e) {}\n"
        "fail('second');\n";
    for (const debug::ExceptionMode mode : {debug::ExceptionMode::Uncaught, debug::ExceptionMode::All}) {
        Watcher w;
        debug::setExceptionMode(mode);
        std::vector<bool> uncaught;
        w.onPause = [&](debug::Paused& p) {
            CHECK(p.reason() == PauseReason::Exception);
            CHECK(p.frames()[0].function == "fail");
            CHECK(p.frames()[0].location.line == 2);
            uncaught.push_back(p.uncaught());
            return Resume::Continue;
        };
        CHECK(run("throws.js", source).thrown);
        CHECK(uncaught == (mode == debug::ExceptionMode::All ? std::vector<bool>{false, true}
                                                             : std::vector<bool>{true}));
    }
}

TEST_CASE("debugger: a property is watched from a debugger statement on") {
    bronze::ShadowStackFrame frame;
    Watcher w;
    std::vector<std::string> writes;
    w.onPause = [&](debug::Paused& p) {
        if (p.reason() == PauseReason::DebuggerStatement) {
            const embed::CallResult o = p.evaluate("o");
            REQUIRE(!o.thrown);
            CHECK(p.watchProperty(o.value, "absent") == 0);
            CHECK(p.watchProperty(o.value, "n") != 0);
        } else {
            CHECK(p.reason() == PauseReason::PropertyWrite);
            writes.push_back(p.write());
        }
        return Resume::Continue;
    };
    CHECK(number(run("watch.js",
                     "const o = { n: 1 };\n"
                     "debugger;\n"
                     "o.n = 2;\n"
                     "o.n++;\n"
                     "o.n;\n")) == 3);
    CHECK(writes == std::vector<std::string>{"n: 1 -> 2", "n: 2 -> 3"});
}

TEST_CASE("import.meta.resolve finds a package by its bare name") {
    bronze::ShadowStackFrame frame;
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "bronze_import_meta_resolve_test";
    fs::create_directories(dir / "node_modules" / "lib");
    std::ofstream(dir / "node_modules" / "lib" / "package.json") << "{ \"name\": \"lib\", \"module\": \"./es.js\" }";
    std::ofstream(dir / "node_modules" / "lib" / "es.js") << "export {};\n";
    std::ofstream(dir / "main.mjs") << "globalThis.resolvedLib = import.meta.resolve('lib');\nexport {};\n";
    bronze::eval::installDefaultDynamicHooks();
    bronze::eval::EvalOptions options;
    options.filename = (dir / "main.mjs").string();
    options.livesForProcess = true;
    const embed::CallResult ran = bronze::eval::evalFile(options.filename, options);
    CHECK_MESSAGE(!ran.thrown, debug::describe(ran.value, 1000));
    const embed::CallResult url = run("resolved.js", "String(globalThis.resolvedLib);\n");
    REQUIRE(!url.thrown);
    const std::string text = embed::toUtf8(url.value);
    CHECK(text.rfind("file://", 0) == 0);
    CHECK(text.find("/node_modules/lib/es.js") != std::string::npos);
}
