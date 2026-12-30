#pragma once

// `bronze check-source --plant <n>`: how much of what is wrong the comparison
// with the source notices. In each program, `n` times, one thing is changed in
// the IL of a function that is the same as its source (check/plant.h), and the
// program is compared again.

#include "modules/modules.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bronze::cli {

// What a host that runs the programs has for them
struct Host {
    std::vector<std::string> globals;
    std::vector<modules::ModuleRoot> roots;
};

// `work` for each number under `count`, on a few threads.
void atOnce(size_t count, const std::function<void(size_t)>& work);

// Prints each change after which every function is still said to be what it was:
//
//   accepted <tab> <file> <tab> <change> <tab> <kind> <tab> <what>
//
// `bronze build <file> --planted <change>` builds the program with it. With a
// file `to`, nothing is compared, and each program is written out for formal/ as
// it is, after a line `; program <tab> <file>`, and with each change, after one
// `; planted` with what is printed above.
int checkPlanted(const std::vector<std::string>& paths, const Host& host, size_t count, uint64_t seed, const std::string& to);

// `--run-planted <accepted> <folder>`: builds and runs each program of the lines above, as it is and with its change. Where what it
// prints or how it ends differs the line is `MISSED`: what was accepted is wrong. Where it does not, the change is `unseen` there.
int runPlanted(const std::string& bronze, const std::string& accepted, const std::string& folder);

}  // namespace bronze::cli
