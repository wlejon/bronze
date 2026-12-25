#include "cli/test_cmd.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

#include "cli/driver_helpers.h"
#include "cli/tiers_compare.h"
#include "host/cli_proc.h"
#include "host/cli_sys.h"

namespace bronze::cli {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr const char* kUsage =
    "Usage: bronze test [flags] [files or folders]\n"
    "  Runs *.test.*, *-test.*, *_test.*, test-*.*, test.* and what is in a folder\n"
    "  named test, each file in a process of its own. Files use node:test and\n"
    "  node:assert. A file given by name runs whatever it is called.\n"
    "  --name <regexp>       only tests whose names, joined by spaces, match\n"
    "  --skip-name <regexp>  not those\n"
    "  --only                only tests marked { only: true }\n"
    "  --watch               run again what a changed file is read by\n"
    "  --coverage            say which lines and functions did not run\n"
    "  --json                one JSON object instead of text\n"
    "  --verbose             name the tests that pass, and show all output\n"
    "  --timeout <ms>        for a file (default 120000; 0: none)\n"
    "  --jobs <n>            files at once (default: up to 4)\n"
    "  --tiers               run each file interpreted, with every function optimized\n"
    "                        early and as usual, and compare; where they differ, name the\n"
    "                        function whose optimized code is to blame\n"
    "  --plain               compile as `bronze run` does: faster code, and no values\n"
    "                        in failures\n";

struct Plan {
    std::vector<std::string> asked;
    std::vector<std::string> forwarded;  // the flags a worker takes as they were
    TestReportOptions report;
    unsigned jobs = 1;
    bool watch = false;
    bool tiers = false;
};

bool startsWith(const std::string& s, std::string_view head) { return s.rfind(head, 0) == 0; }
bool endsWith(const std::string& s, std::string_view tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

bool isTestFile(const fs::path& path, bool inTestFolder) {
    static const std::set<std::string> extensions = {".js", ".mjs", ".cjs", ".jsx", ".ts", ".mts", ".cts", ".tsx"};
    if (extensions.count(path.extension().string()) == 0) return false;
    const std::string stem = path.stem().string();
    if (endsWith(stem, ".d")) return false;
    // What comparing tiers writes beside a program.
    if (stem.find(".tiers-") != std::string::npos) return false;
    return inTestFolder || stem == "test" || startsWith(stem, "test-") || endsWith(stem, ".test") ||
           endsWith(stem, "-test") || endsWith(stem, "_test");
}

void findTests(const fs::path& folder, bool inTestFolder, std::vector<std::string>& out) {
    std::error_code ec;
    std::vector<fs::directory_entry> entries;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) entries.push_back(*it);
    std::sort(entries.begin(), entries.end());
    for (const fs::directory_entry& e : entries) {
        const std::string name = e.path().filename().string();
        if (e.is_directory(ec)) {
            if (name == "node_modules" || startsWith(name, ".")) continue;
            findTests(e.path(), inTestFolder || name == "test", out);
        } else if (isTestFile(e.path(), inTestFolder)) {
            out.push_back(e.path().lexically_normal().generic_string());
        }
    }
}

bool collect(const Plan& plan, std::vector<std::string>& files, std::string& error) {
    if (plan.asked.empty()) {
        findTests(".", false, files);
        return true;
    }
    for (const std::string& asked : plan.asked) {
        std::error_code ec;
        if (fs::is_directory(asked, ec)) {
            findTests(asked, fs::path(asked).lexically_normal().filename() == "test", files);
        } else if (fs::is_regular_file(asked, ec)) {
            files.push_back(asked);
        } else {
            error = "error: no file or folder " + asked + "\n";
            return false;
        }
    }
    std::set<std::string> seen;
    std::erase_if(files, [&](const std::string& f) { return !seen.insert(f).second; });
    return true;
}

std::vector<std::string> readLines(const fs::path& path) {
    std::vector<std::string> out;
    std::ifstream in(path, std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        // The last one of a process that was stopped may be cut short.
        if (!line.empty() && line.back() == '}') out.push_back(line);
    }
    return out;
}

std::vector<TestFileResult> runFiles(const Plan& plan, const std::vector<std::string>& files) {
    std::vector<TestFileResult> results(files.size());
    std::error_code ec;
    const fs::path folder = fs::temp_directory_path(ec);
    const std::string exe = host::ownExecutablePath();
    const std::string stamp = std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    const auto eventsPath = [&](size_t i) {
        return folder / ("bronze-test-run-" + stamp + "-" + std::to_string(i) + ".jsonl");
    };
    host::ProcOptions options;
    options.timeoutMs = plan.report.timeoutMs;
    options.mergeStderr = true;

    std::map<uint64_t, size_t> running;
    size_t next = 0;
    while (next < files.size() || !running.empty()) {
        while (next < files.size() && running.size() < plan.jobs) {
            std::vector<std::string> argv = {exe, "test", "--worker", eventsPath(next).string()};
            argv.insert(argv.end(), plan.forwarded.begin(), plan.forwarded.end());
            argv.push_back(files[next]);
            results[next].file = files[next];
            running[host::spawnProcess(argv, options)] = next;
            ++next;
        }
        const std::optional<host::ProcResult> ended = host::waitAnyProcess();
        if (!ended) break;
        const auto it = running.find(ended->id);
        if (it == running.end()) continue;
        const size_t index = it->second;
        running.erase(it);
        TestFileResult& r = results[index];
        r.exitCode = ended->exitCode;
        r.timedOut = ended->timedOut;
        r.spawnError = ended->spawnError;
        r.output = ended->stdoutText + ended->stderrText;
        r.events = readLines(eventsPath(index));
        fs::remove(eventsPath(index), ec);
    }
    return results;
}

bool runAndReport(const Plan& plan, const std::vector<std::string>& files, std::vector<TestFileResult>& results) {
    const auto start = Clock::now();
    results = runFiles(plan, files);
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return reportTests(results, plan.report, ms);
}

int compareTestTiers(const Plan& plan, const std::vector<std::string>& files) {
    TierOptions options;
    options.timeoutMs = plan.report.timeoutMs;
    std::vector<TierReport> reports;
    for (const std::string& file : files) {
        TierProgram program;
        program.file = file;
        program.flags = plan.forwarded;
        program.test = true;
        reports.push_back(compareTiers(program, options));
    }
    return printTierReports(reports, plan.report.json);
}

// Runs what is there, and again whatever reads a file that has changed, until
// the process is stopped.
int watchTests(const Plan& plan, std::vector<std::string> files) {
    std::map<std::string, std::set<std::string>> readBy;  // a file, and the tests that read it
    std::map<std::string, fs::file_time_type> times;
    const auto timeOf = [](const std::string& path) {
        std::error_code ec;
        const fs::file_time_type t = fs::last_write_time(path, ec);
        return ec ? fs::file_time_type::min() : t;
    };
    const auto run = [&](const std::vector<std::string>& these) {
        // Taken before the run: a change made during it is one to run for.
        for (const std::string& f : these) times.emplace(f, timeOf(f));
        std::vector<TestFileResult> results;
        runAndReport(plan, these, results);
        for (const TestFileResult& r : results) {
            readBy[r.file].insert(r.file);
            for (const std::string& read : testFilesRead(r)) {
                readBy[read].insert(r.file);
                times.emplace(read, timeOf(read));
            }
        }
        std::printf("watching %zu files\n", times.size());
        std::fflush(stdout);
    };
    run(files);
    for (int round = 1;; ++round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::set<std::string> again;
        for (auto& [path, time] : times) {
            const fs::file_time_type now = timeOf(path);
            if (now == time) continue;
            time = now;
            const auto it = readBy.find(path);
            if (it != readBy.end()) again.insert(it->second.begin(), it->second.end());
        }
        if (round % 8 == 0) {
            std::vector<std::string> found;
            std::string ignored;
            if (collect(plan, found, ignored)) {
                for (const std::string& f : found) {
                    if (std::find(files.begin(), files.end(), f) == files.end()) again.insert(f);
                }
                files = std::move(found);
            }
        }
        std::erase_if(again, [](const std::string& f) {
            std::error_code ec;
            return !fs::is_regular_file(f, ec);
        });
        if (!again.empty()) run({again.begin(), again.end()});
    }
}

bool wholeNumber(const std::string& text, int64_t& out) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    out = std::strtoll(text.c_str(), nullptr, 10);
    return true;
}

}  // namespace

std::optional<int> runTestCommand(int argc, char** argv) {
    if (argc < 2 || std::string_view(argv[1]) != "test") return std::nullopt;
    Plan plan;
    plan.report.timeoutMs = 120000;
    plan.jobs = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
    TestWorkerOptions worker;
    worker.settings = commandLineSettings();
    std::string error;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const int first = i;
        const auto forward = [&] {
            for (int k = first; k <= i; ++k) plan.forwarded.emplace_back(argv[k]);
        };
        std::string value;
        const auto takes = [&](const char* name) { return takeFlagValue(arg, name, i, argc, argv, value, error); };
        int64_t number = 0;
        if (arg == "--help" || arg == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        }
        if (takeCompileSetting(arg, i, argc, argv, worker.settings, error)) {
            forward();
        } else if (takes("--worker")) {
            worker.eventsPath = value;
        } else if (takes("--name")) {
            worker.pattern = value;
            forward();
        } else if (takes("--skip-name")) {
            worker.skipPattern = value;
            forward();
        } else if (takes("--timeout")) {
            if (error.empty() && !wholeNumber(value, plan.report.timeoutMs)) error = "error: --timeout takes milliseconds\n";
        } else if (takes("--jobs")) {
            if (error.empty() && (!wholeNumber(value, number) || number == 0)) error = "error: --jobs takes a number\n";
            plan.jobs = static_cast<unsigned>(number);
        } else if (arg == "--only") {
            worker.only = true;
            forward();
        } else if (arg == "--coverage") {
            worker.coverage = plan.report.coverage = true;
            forward();
        } else if (arg == "--plain") {
            worker.plain = true;
            forward();
        } else if (arg == "--watch") {
            plan.watch = true;
        } else if (arg == "--tiers") {
            plan.tiers = true;
        } else if (arg == "--json") {
            plan.report.json = true;
        } else if (arg == "--verbose") {
            plan.report.verbose = true;
        } else if (!arg.empty() && arg[0] == '-') {
            return fail("error: unknown flag " + arg + " for bronze test\n");
        } else {
            plan.asked.push_back(arg);
        }
        if (!error.empty()) return fail(error);
    }
    if (worker.coverage && worker.plain) {
        return fail("error: --coverage counts with the checks --plain leaves out\n");
    }
    if (plan.tiers && (worker.coverage || plan.watch)) {
        return fail("error: --tiers goes with neither --coverage nor --watch\n");
    }
    if (!worker.eventsPath.empty()) {
        if (plan.asked.size() != 1) return fail("error: --worker runs one file\n");
        worker.file = plan.asked.front();
        return runTestWorker(worker);
    }

    std::vector<std::string> files;
    if (!collect(plan, files, error)) return fail(error);
    if (files.empty() && !plan.watch) {
        return fail("error: no test files found; they are called *.test.js, test-*.js and so on, or are in a folder "
                    "named test\n");
    }
    if (plan.watch) return watchTests(plan, std::move(files));
    if (plan.tiers) return compareTestTiers(plan, files);
    std::vector<TestFileResult> results;
    return runAndReport(plan, files, results) ? 0 : 1;
}

}  // namespace bronze::cli
