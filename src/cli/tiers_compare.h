#pragma once

#include <cstdint>
#include <string>
#include <vector>

// One program run in each of the ways bronze executes JavaScript, each in a
// process of its own, and what they print compared: the interpreter's is
// taken as right. Where one differs, the function whose optimized code is to
// blame is found by leaving functions unoptimized, and the program is cut to
// the lines the difference needs.
namespace bronze::cli {

enum class TierVariant {
    Interpreted,  // no function leaves the interpreter
    Optimized,    // each function is optimized after a few calls
    Usual,        // as `bronze run` does it
    Compiled,     // `bronze build`, and the program it makes
};

struct TierProgram {
    std::string file;
    std::vector<std::string> flags;  // ahead of the file
    std::vector<std::string> args;   // the program's own
    // A file for `bronze test`: how each test ended is compared too, and it
    // is not built.
    bool test = false;
};

struct TierOptions {
    // Runs with Math.random seeded 1 to this. A program always gets a seed, so
    // that every run of it draws the same numbers.
    uint64_t seeds = 1;
    bool build = true;
    bool reduce = true;
    int64_t timeoutMs = 60000;   // for a run
    int64_t searchMs = 180000;   // to find the function, and again to cut lines
};

struct TierFunction {
    std::string name;   // as the program calls it; "" for one without
    std::string place;  // file:line
};

struct TierReport {
    std::string file;
    std::string error;     // why nothing could be compared
    std::string ended;     // how it ended when that was not well: the same in each
    std::string notBuilt;  // why the built program is not among the runs
    bool differs = false;

    TierVariant variant = TierVariant::Optimized;  // the first that differs
    uint64_t seed = 1;
    std::string difference;
    std::vector<TierFunction> blamed;
    std::string blameNote;  // why there is none, or what is odd about it
    std::string smallestFile;
    std::string smallest;  // its text
    std::string reduceNote;

    bool ok() const { return error.empty() && !differs; }
};

TierReport compareTiers(const TierProgram& program, const TierOptions& options);

// Prints them, a line each for those that agree; 0 when all do.
int printTierReports(const std::vector<TierReport>& reports, bool json);

}  // namespace bronze::cli
