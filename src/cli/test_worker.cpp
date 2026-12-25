// One test file, run in a process of its own: what `bronze test` starts for
// each. Events go to a file rather than stdout, which is the program's.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <utility>

#include "cli/debug_json.h"
#include "cli/driver_helpers.h"
#include "cli/explain.h"
#include "cli/test_cmd.h"
#include "cli/test_lib.h"
#include "embed/embed.h"
#include "embed/embed_coverage.h"
#include "embed/embed_object_builder.h"
#include "eval/eval.h"
#include "host/cli_sys.h"
#include "modules/json_file.h"
#include "runtime/exception.h"
#include "runtime/gc.h"

namespace bronze::cli {

namespace {

namespace debug = embed::debug;

bool writeIfNew(const std::filesystem::path& path, const std::string& text) {
    std::string there;
    if (modules::readTextFile(path, there) && there == text) return true;
    // Another worker may be writing the same: each writes its own and renames.
    static int count = 0;
    std::error_code ec;
    std::filesystem::path own = path;
    own += "." + std::to_string(reinterpret_cast<uintptr_t>(&there) ^
                                static_cast<uintptr_t>(std::filesystem::file_time_type::clock::now().time_since_epoch().count())) +
           std::to_string(++count);
    {
        std::ofstream out(own, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out) return false;
    }
    std::filesystem::rename(own, path, ec);
    if (!ec) return true;
    std::filesystem::remove(own, ec);
    return modules::readTextFile(path, there) && there == text;
}

uint64_t hashOf(const std::string& text) {
    uint64_t h = 14695981039346656037ull;
    for (const char c : text) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    return h;
}

// The debugger of a test: explains what is thrown, and counts what runs.
class TestWatcher : public Explainer {
public:
    TestWatcher(std::string libFolder, bool coverage)
        : Explainer({libFolder, "/node_modules/"}), libFolder_(std::move(libFolder)), coverage_(coverage) {}

    void scriptLoaded(const debug::ScriptInfo& script) override {
        if (coverage_ && isProgram(script.file)) debug::coverScript(script.id);
    }
    bool isProgram(const std::string& file) const {
        const std::string path = std::filesystem::path(file).generic_string();
        return path.find(libFolder_) == std::string::npos && path.find("/node_modules/") == std::string::npos;
    }

private:
    std::string libFolder_;
    bool coverage_;
};

struct Worker {
    std::FILE* events = nullptr;
    std::unique_ptr<TestWatcher> watcher;
    std::unique_ptr<embed::Persistent> host;
    bool coverage = false;
    bool closed = false;

    void write(const std::string& line) {
        if (!events) return;
        std::fwrite(line.data(), 1, line.size(), events);
        std::fputc('\n', events);
        std::fflush(events);
    }
    void uncaught(embed::Value thrown, const char* what) {
        const embed::Persistent held(thrown);
        JsonObject o;
        o.text("type", "uncaught").text("what", what).text("text", embed::uncaughtReport(held.get()));
        if (watcher) {
            if (const std::string why = watcher->of(held.get()); !why.empty()) o.text("explained", why);
        }
        write(o.str());
    }
    void invoke(const char* name) {
        if (!host) return;
        const embed::Value fn = embed::getProperty(host->get(), name);
        if (!embed::isFunction(fn)) return;
        const embed::CallResult r = embed::call(fn, host->get(), {});
        if (r.thrown) uncaught(r.value, "uncaught");
    }

    // The program has ended, by itself or by `Bronze.exit`.
    void close() {
        if (std::exchange(closed, true)) return;
        invoke("close");
        if (watcher) {
            std::vector<std::string> files;
            for (const debug::ScriptInfo& s : debug::scripts()) {
                if (!watcher->isProgram(s.file)) continue;
                files.push_back(jsonQuoted(s.file));
                for (const std::string& source : s.sources) files.push_back(jsonQuoted(source));
            }
            write(JsonObject().text("type", "files").raw("files", jsonArray(files)).str());
        }
        if (coverage) {
            for (const debug::FileCoverage& f : debug::coverage()) writeCoverage(f);
        }
        if (watcher) debug::detach();
        eval::stopBackgroundCompiles();
        if (events) std::fclose(events);
        events = nullptr;
    }
    void writeCoverage(const debug::FileCoverage& f) {
        std::vector<std::string> lines;
        for (const debug::CoveredLine& l : f.lines) {
            lines.push_back("[" + std::to_string(l.line) + (l.reached ? ",1]" : ",0]"));
        }
        std::vector<std::string> functions;
        for (const debug::CoveredFunction& fn : f.functions) {
            functions.push_back("[" + jsonQuoted(fn.name) + "," + std::to_string(fn.line) + (fn.reached ? ",1]" : ",0]"));
        }
        write(JsonObject()
                  .text("type", "coverage")
                  .text("file", f.file)
                  .raw("lines", jsonArray(lines))
                  .raw("functions", jsonArray(functions))
                  .str());
    }
};

// Never destroyed: `Bronze.exit` ends the process from inside the program.
Worker& worker() {
    static auto* w = new Worker();
    return *w;
}

void closeWorker() { worker().close(); }

void onRejection(embed::PromiseRejectionOperation op, embed::Value, embed::Value reason) {
    if (op == embed::PromiseRejectionOperation::Unhandled) worker().uncaught(reason, "unhandled rejection");
}

std::string textArgument(std::span<const embed::Value> args) {
    return args.empty() || !embed::isString(args[0]) ? std::string() : embed::toUtf8(args[0]);
}

}  // namespace

bool installTestLibrary(std::vector<modules::ModuleRoot>& roots, std::string& folder, std::string& error) {
    const std::string test = nodeTestSource();
    const std::string assertion = nodeAssertSource();
    const std::string strict = nodeAssertStrictSource();
    char name[40];
    std::snprintf(name, sizeof(name), "bronze-test-%016llx",
                  static_cast<unsigned long long>(hashOf(test + assertion + strict)));
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) {
        error = "no temporary folder: " + ec.message();
        return false;
    }
    dir /= name;
    std::filesystem::create_directories(dir, ec);
    if (ec || !writeIfNew(dir / "test.cjs", test) || !writeIfNew(dir / "assert.cjs", assertion) ||
        !writeIfNew(dir / "assert-strict.cjs", strict)) {
        error = "cannot write " + dir.string();
        return false;
    }
    folder = name;
    roots.push_back({"node:test", dir / "test.cjs"});
    for (const char* prefix : {"node:", ""}) {
        roots.push_back({prefix + std::string("assert"), dir / "assert.cjs"});
        roots.push_back({prefix + std::string("assert/strict"), dir / "assert-strict.cjs"});
    }
    return true;
}

int runTestWorker(const TestWorkerOptions& options) {
    embed::setupIo();
    std::vector<modules::ModuleRoot> roots;
    std::string libFolder;
    std::string error;
    if (!installTestLibrary(roots, libFolder, error)) return fail("error: " + error + "\n");

    Worker& w = worker();
    w.events = std::fopen(options.eventsPath.c_str(), "wb");
    if (!w.events) return fail("error: cannot write " + options.eventsPath + "\n");
    w.coverage = options.coverage && !options.plain;
    if (!options.plain) {
        w.watcher = std::make_unique<TestWatcher>(libFolder, w.coverage);
        debug::attach(w.watcher.get());
        debug::setExceptionMode(debug::ExceptionMode::All);
    }

    ShadowStackFrame rootFrame;
    eval::installDefaultDynamicHooks();
    host::installCliHost({{}, host::ownExecutablePath(), &closeWorker});
    embed::setPromiseRejectionHook(&onRejection);
    {
        embed::ObjectBuilder b;
        b.set("libFolder", libFolder);
        b.set("pattern", options.pattern);
        b.set("skipPattern", options.skipPattern);
        b.set("only", options.only);
        b.def("event", 1, [](embed::Value, std::span<const embed::Value> args) -> embed::Value {
            worker().write(textArgument(args));
            return embed::undefined();
        });
        b.def("explain", 1, [](embed::Value, std::span<const embed::Value> args) -> embed::Value {
            Worker& me = worker();
            return embed::fromUtf8(me.watcher && !args.empty() ? me.watcher->of(args[0]) : std::string());
        });
        w.host = std::make_unique<embed::Persistent>(b.build());
        embed::registerGlobal(kTestHostGlobal, w.host->get());
    }

    eval::EvalOptions run;
    run.filename = options.file;
    run.hostGlobals = {"Bronze", kTestHostGlobal};
    run.moduleRoots = roots;
    run.publishTopLevel = true;
    run.livesForProcess = true;
    run.settings = options.settings;
    const embed::CallResult result = eval::evalFile(options.file, run);
    const embed::Persistent thrown(result.value);
    if (result.thrown) w.uncaught(thrown.get(), "uncaught");
    w.invoke("end");
    embed::drainMicrotasks();
    w.close();
    std::fflush(stdout);
    std::fflush(stderr);
    return result.thrown ? 1 : 0;
}

}  // namespace bronze::cli
