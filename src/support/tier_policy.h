#pragma once

#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace bronze::support {

// How far this process optimizes the programs it runs or builds, for whoever
// compares the tiers with each other (`bronze check --against-tiers`). Read
// once from the environment, so that a child process is told by its parent:
//   BRONZE_TIERS=0          every function stays in the interpreter
//   BRONZE_TIERS=2          each function is optimized after a few calls, each
//                           loop after a few turns, and the program waits for
//                           the code: the same calls enter it in every run
//   BRONZE_TIERS_SKIP=file  the functions named there, one per line, are not
//                           optimized, in a run or in a build
//   BRONZE_TIERS_LIST=file  each program's functions are appended there
struct TierPolicy {
    enum class Tiers { AsUsual, Interpreted, Optimized };

    Tiers tiers = Tiers::AsUsual;
    std::unordered_set<std::string> skipped;
    std::string listPath;

    // `name` is the one the function is compiled under, whose wrapper goes
    // with it.
    bool mayOptimize(std::string_view name) const;
};
const TierPolicy& tierPolicy();

// Appends lines to TierPolicy::listPath, which is set.
void appendTierList(const std::vector<std::string>& lines);

}  // namespace bronze::support
