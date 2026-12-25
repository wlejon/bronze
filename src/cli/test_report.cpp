// What `bronze test` prints: the failures, each with the line it failed at and
// the values there, then counts; or everything as one JSON object.

#include <algorithm>
#include <cstdio>
#include <map>
#include <sstream>
#include <utility>

#include "cli/debug_json.h"
#include "cli/test_cmd.h"
#include "modules/json_file.h"

namespace bronze::cli {

namespace {

using modules::jsonMember;
using modules::jsonText;

constexpr size_t kMaxStackLines = 8;
constexpr size_t kMaxOutput = 20000;

struct Event {
    std::string line;  // as the worker wrote it
    json::ValuePtr parsed;

    std::string text(std::string_view key) const { return jsonText(jsonMember(*parsed, key)); }
    const json::Value* at(std::string_view key) const { return jsonMember(*parsed, key); }
};

double numberOf(const json::Value* v) { return v && v->kind == json::Value::Kind::Number ? v->number : 0; }

std::string nameOf(const Event& e) {
    std::string out;
    if (const json::Value* names = e.at("name")) {
        for (const auto& n : names->elements) out += (out.empty() ? "" : " > ") + jsonText(n.get());
    }
    return out;
}

struct Counts {
    size_t passed = 0;
    size_t failed = 0;
    size_t skipped = 0;
    size_t todo = 0;
};

struct FileReport {
    const TestFileResult* result = nullptr;
    std::vector<Event> tests;     // pass, fail, skip and todo
    std::vector<Event> uncaught;
    std::vector<Event> coverage;
    std::string stopped;  // why the process itself is a failure
    Counts counts;
    bool failed = false;
};

FileReport read(const TestFileResult& result) {
    FileReport r;
    r.result = &result;
    std::string running;
    for (const std::string& line : result.events) {
        std::string error;
        Event e{line, json::parse(modules::jsonUnits(line), error)};
        if (!e.parsed || e.parsed->kind != json::Value::Kind::Object) continue;
        const std::string type = e.text("type");
        if (type == "begin") {
            running = nameOf(e);
            continue;
        }
        if (type == "uncaught") {
            r.uncaught.push_back(std::move(e));
        } else if (type == "coverage") {
            r.coverage.push_back(std::move(e));
        } else if (type == "pass" || type == "fail" || type == "skip" || type == "todo") {
            const bool suite = e.text("kind") == "suite";
            if (type == "pass") ++r.counts.passed;
            else if (type == "fail") ++r.counts.failed;
            else if (type == "skip" && !suite) ++r.counts.skipped;
            else if (type == "todo") ++r.counts.todo;
            if (nameOf(e) == running) running.clear();
            r.tests.push_back(std::move(e));
        }
    }
    const std::string during = running.empty() ? "" : " while running \"" + running + "\"";
    if (!result.spawnError.empty()) r.stopped = "it could not be started: " + result.spawnError;
    else if (result.timedOut) r.stopped = "stopped after its time was over" + during;
    else if (result.exitCode != 0 && r.uncaught.empty()) {
        r.stopped = "the process ended with code " + std::to_string(result.exitCode) + during;
    }
    r.counts.failed += r.uncaught.size() + (r.stopped.empty() ? 0 : 1);
    r.failed = r.counts.failed != 0;
    // A script that uses no test runner says by ending well that it passed.
    if (!r.failed && r.tests.empty()) ++r.counts.passed;
    return r;
}

// ---- text ------------------------------------------------------------------

void printIndented(const std::string& text, const char* indent) {
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);) {
        if (line.empty()) std::printf("\n");
        else std::printf("%s%s\n", indent, line.c_str());
    }
}

// The frames of a stack that are the program's.
void printStack(const std::string& stack) {
    std::istringstream lines(stack);
    size_t shown = 0;
    for (std::string line; shown < kMaxStackLines && std::getline(lines, line);) {
        if (line.rfind("    at ", 0) != 0 || line.find("bronze-test-") != std::string::npos) continue;
        std::printf("  %s\n", line.c_str() + 2);
        ++shown;
    }
}

void printError(const json::Value& error) {
    const std::string name = jsonText(jsonMember(error, "name"));
    const std::string message = jsonText(jsonMember(error, "message"));
    const bool assertion = jsonText(jsonMember(error, "code")) == "ERR_ASSERTION";
    printIndented(name.empty() || assertion ? message : name + ": " + message, "  ");
    if (const std::string d = jsonText(jsonMember(error, "difference")); !d.empty()) printIndented(d, "  ");
    if (const std::string why = jsonText(jsonMember(error, "explained")); !why.empty()) printIndented("at " + why, "  ");
    printStack(jsonText(jsonMember(error, "stack")));
    if (const json::Value* cause = jsonMember(error, "cause"); cause && cause->kind == json::Value::Kind::Object) {
        std::printf("  caused by\n");
        printError(*cause);
    }
}

std::string placeOf(const Event& e) {
    const json::Value* place = e.at("place");
    if (!place || place->kind != json::Value::Kind::Object) return {};
    return jsonText(jsonMember(*place, "file")) + ":" +
           std::to_string(static_cast<uint64_t>(numberOf(jsonMember(*place, "line"))));
}

void printOutput(const FileReport& r) {
    const std::string& all = r.result->output;
    if (all.empty()) return;
    std::printf("output of %s:\n", r.result->file.c_str());
    if (all.size() <= kMaxOutput) {
        printIndented(all, "  | ");
        return;
    }
    size_t from = all.find('\n', all.size() - kMaxOutput);
    from = from == std::string::npos ? all.size() - kMaxOutput : from + 1;
    std::printf("  | (%zu bytes before this)\n", from);
    printIndented(all.substr(from), "  | ");
}

void printFile(const FileReport& r, bool verbose) {
    if (!r.failed) {
        std::printf("ok    %s (%zu passed)\n", r.result->file.c_str(), r.counts.passed);
    } else {
        std::printf("FAIL  %s (%zu failed, %zu passed)\n", r.result->file.c_str(), r.counts.failed, r.counts.passed);
    }
    for (const Event& e : r.tests) {
        const std::string type = e.text("type");
        const std::string name = nameOf(e);
        if (type == "fail") {
            const std::string place = placeOf(e);
            std::printf("\nFAIL  %s%s\n", name.empty() ? "(after all tests)" : name.c_str(),
                        place.empty() ? "" : ("  " + place).c_str());
            if (const json::Value* error = e.at("error")) printError(*error);
        } else if (verbose) {
            const std::string reason = e.text("reason");
            std::printf("  %-5s %s (%.1f ms)%s\n", type.c_str(), name.c_str(), numberOf(e.at("ms")),
                        reason.empty() ? "" : (" " + reason).c_str());
        }
        if (type == "fail" || verbose) {
            if (const json::Value* notes = e.at("notes")) {
                for (const auto& n : notes->elements) printIndented(jsonText(n.get()), "  note: ");
            }
        }
    }
    for (const Event& e : r.uncaught) {
        std::printf("\nFAIL  %s in %s\n", e.text("what").c_str(), r.result->file.c_str());
        printIndented(e.text("text"), "  ");
        if (const std::string why = e.text("explained"); !why.empty()) printIndented("at " + why, "  ");
    }
    if (!r.stopped.empty()) std::printf("\nFAIL  %s: %s\n", r.result->file.c_str(), r.stopped.c_str());
    if (r.failed || verbose) printOutput(r);
    if (r.failed) std::printf("\n");
}

// ---- coverage --------------------------------------------------------------

struct Coverage {
    std::map<uint32_t, bool> lines;
    std::map<std::pair<uint32_t, std::string>, bool> functions;

    double percent() const {
        const auto reached = std::count_if(lines.begin(), lines.end(), [](const auto& l) { return l.second; });
        return lines.empty() ? 100.0 : 100.0 * static_cast<double>(reached) / static_cast<double>(lines.size());
    }
    // "4, 9-12": lines nothing ran in between are one range.
    std::string missing() const {
        std::string out;
        uint32_t first = 0;
        uint32_t last = 0;
        const auto close = [&] {
            if (first == 0) return;
            out += (out.empty() ? "" : ", ") + std::to_string(first);
            if (last != first) out += "-" + std::to_string(last);
            first = 0;
        };
        for (const auto& [line, reached] : lines) {
            if (reached) {
                close();
                continue;
            }
            if (first == 0) first = line;
            last = line;
        }
        close();
        return out;
    }
};

// Every file's, what any test reached counting as reached. Test files are left
// out: they are what does the covering.
std::map<std::string, Coverage> merged(const std::vector<FileReport>& files) {
    std::map<std::string, Coverage> out;
    for (const FileReport& r : files) {
        for (const Event& e : r.coverage) {
            const std::string file = e.text("file");
            const bool isTest = std::any_of(files.begin(), files.end(), [&](const FileReport& t) {
                const std::string& name = t.result->file;
                return file == name || (file.size() > name.size() && file[file.size() - name.size() - 1] == '/' &&
                                        file.compare(file.size() - name.size(), name.size(), name) == 0);
            });
            if (isTest) continue;
            Coverage& c = out[file];
            if (const json::Value* lines = e.at("lines")) {
                for (const auto& l : lines->elements) {
                    if (l->elements.size() != 2) continue;
                    bool& reached = c.lines[static_cast<uint32_t>(l->elements[0]->number)];
                    reached = reached || l->elements[1]->number != 0;
                }
            }
            if (const json::Value* functions = e.at("functions")) {
                for (const auto& f : functions->elements) {
                    if (f->elements.size() != 3) continue;
                    bool& reached = c.functions[{static_cast<uint32_t>(f->elements[1]->number), jsonText(f->elements[0].get())}];
                    reached = reached || f->elements[2]->number != 0;
                }
            }
        }
    }
    return out;
}

void printCoverage(const std::map<std::string, Coverage>& all) {
    std::printf("coverage by line:\n");
    for (const auto& [file, c] : all) {
        const std::string missing = c.missing();
        std::printf("  %5.1f %%  %s%s\n", c.percent(), file.c_str(), missing.empty() ? "" : ("  not run: " + missing).c_str());
        std::string names;
        for (const auto& [at, reached] : c.functions) {
            if (!reached && !at.second.empty()) names += (names.empty() ? "" : ", ") + at.second;
        }
        if (!names.empty()) std::printf("           functions not called: %s\n", names.c_str());
    }
}

std::string coverageJson(const std::map<std::string, Coverage>& all) {
    std::vector<std::string> files;
    for (const auto& [file, c] : all) {
        std::vector<std::string> missing;
        for (const auto& [line, reached] : c.lines) {
            if (!reached) missing.push_back(std::to_string(line));
        }
        std::vector<std::string> functions;
        for (const auto& [at, reached] : c.functions) {
            if (!reached) functions.push_back(JsonObject().text("name", at.second).number("line", at.first).str());
        }
        char percent[16];
        std::snprintf(percent, sizeof(percent), "%.1f", c.percent());
        files.push_back(JsonObject()
                            .text("file", file)
                            .raw("percent", percent)
                            .number("lines", c.lines.size())
                            .raw("linesNotRun", jsonArray(missing))
                            .raw("functionsNotCalled", jsonArray(functions))
                            .str());
    }
    return jsonArray(files);
}

std::string fileJson(const FileReport& r) {
    std::vector<std::string> tests;
    for (const Event& e : r.tests) tests.push_back(e.line);
    std::vector<std::string> uncaught;
    for (const Event& e : r.uncaught) uncaught.push_back(e.line);
    JsonObject o;
    o.text("file", r.result->file).flag("ok", !r.failed).raw("tests", jsonArray(tests));
    if (!uncaught.empty()) o.raw("uncaught", jsonArray(uncaught));
    if (!r.stopped.empty()) o.text("stopped", r.stopped);
    if (!r.result->output.empty()) o.text("output", r.result->output);
    return o.str();
}

}  // namespace

bool reportTests(const std::vector<TestFileResult>& results, const TestReportOptions& options, double elapsedMs) {
    std::vector<FileReport> files;
    files.reserve(results.size());
    Counts total;
    for (const TestFileResult& r : results) {
        files.push_back(read(r));
        const Counts& c = files.back().counts;
        total.passed += c.passed;
        total.failed += c.failed;
        total.skipped += c.skipped;
        total.todo += c.todo;
    }
    const std::map<std::string, Coverage> coverage = options.coverage ? merged(files) : std::map<std::string, Coverage>{};
    if (options.json) {
        std::vector<std::string> each;
        for (const FileReport& r : files) each.push_back(fileJson(r));
        JsonObject o;
        o.flag("ok", total.failed == 0)
            .number("passed", total.passed)
            .number("failed", total.failed)
            .number("skipped", total.skipped)
            .number("todo", total.todo)
            .number("ms", static_cast<uint64_t>(elapsedMs))
            .raw("files", jsonArray(each));
        if (options.coverage) o.raw("coverage", coverageJson(coverage));
        std::printf("%s\n", o.str().c_str());
    } else {
        for (const FileReport& r : files) printFile(r, options.verbose);
        if (options.coverage) printCoverage(coverage);
        std::printf("%zu passed, %zu failed", total.passed, total.failed);
        if (total.skipped != 0) std::printf(", %zu skipped", total.skipped);
        if (total.todo != 0) std::printf(", %zu todo", total.todo);
        std::printf(" in %zu files, %.1f s\n", files.size(), elapsedMs / 1000.0);
    }
    std::fflush(stdout);
    return total.failed == 0;
}

std::vector<std::string> testFilesRead(const TestFileResult& result) {
    std::vector<std::string> out;
    for (const std::string& line : result.events) {
        std::string error;
        const json::ValuePtr v = json::parse(modules::jsonUnits(line), error);
        if (!v || v->kind != json::Value::Kind::Object || jsonText(jsonMember(*v, "type")) != "files") continue;
        if (const json::Value* files = jsonMember(*v, "files")) {
            for (const auto& f : files->elements) out.push_back(jsonText(f.get()));
        }
    }
    return out;
}

}  // namespace bronze::cli
