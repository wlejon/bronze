#pragma once

#include <optional>

namespace bronze::cli {

// `bronze heap [--json] [--limit <n>] <file> [args...]`: runs a program to its
// end and reports what is still on its heap and what keeps it. Null when the
// command line is another command's.
std::optional<int> runHeapCommand(int argc, char** argv);

}  // namespace bronze::cli
