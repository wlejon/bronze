#pragma once

#include <optional>

namespace bronze::cli {

// `bronze check --against-tiers <file> [-- <args>]` (tiers_compare.h). Null
// when the command line is not that.
std::optional<int> runTiersCommand(int argc, char** argv);

}  // namespace bronze::cli
