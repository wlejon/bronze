#pragma once

#include <optional>
#include <string>
#include <vector>

#include "modules/modules.h"

// `bronze test`: finds test files, runs each in a process of its own, and says
// what failed. The files use node:test and node:assert (test_lib.h).
namespace bronze::cli {

// Null when the command line is not `bronze test …`.
std::optional<int> runTestCommand(int argc, char** argv);

// What one file's process is told.
struct TestWorkerOptions {
    std::string file;
    // Where it writes what happens, a JSON object per line, as it happens.
    std::string eventsPath;
    std::string pattern;
    std::string skipPattern;
    bool only = false;
    bool coverage = false;
    // Compiled as `bronze run` does, without what a report of a failure reads
    // the values of its line from.
    bool plain = false;
    modules::CompileSettings settings;
};
int runTestWorker(const TestWorkerOptions& options);

// ---- the report (test_report.cpp) ------------------------------------------

struct TestFileResult {
    std::string file;
    int exitCode = 0;
    bool timedOut = false;
    std::string spawnError;
    std::string output;               // what it printed
    std::vector<std::string> events;  // the lines it wrote
};

struct TestReportOptions {
    bool json = false;
    bool verbose = false;
    bool coverage = false;
    int64_t timeoutMs = 0;
};

// Prints the results; true when nothing failed.
bool reportTests(const std::vector<TestFileResult>& results, const TestReportOptions& options, double elapsedMs);
// The files a run read, as it reported them.
std::vector<std::string> testFilesRead(const TestFileResult& result);

}  // namespace bronze::cli
