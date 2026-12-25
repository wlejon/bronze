#include "cli/tiers_cmd.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

#include "cli/driver_helpers.h"
#include "cli/tiers_compare.h"

namespace bronze::cli {

namespace {

constexpr const char* kUsage =
    "Usage: bronze check --against-tiers [flags] <file> [-- <args...>]\n"
    "  Runs the program interpreted, with every function optimized early, as\n"
    "  `bronze run` does and built, and compares what it prints. When one differs,\n"
    "  names the function whose optimized code is to blame and writes the fewest\n"
    "  lines that show it beside the file (app.js: app.tiers-smallest.js).\n"
    "  --seeds <n>      run it n times, with Math.random seeded 1 to n (default 1)\n"
    "  --timeout <ms>   for a run (default 60000)\n"
    "  --search <s>     to find the function, and again to cut lines (default 180)\n"
    "  --no-build       leave the built program out\n"
    "  --no-reduce      do not cut the program down\n"
    "  --json           one JSON object instead of text\n"
    "  and what `bronze run` takes ahead of the file: --tsconfig, --jsx, ...\n";

bool number(const std::string& text, int64_t& out) {
    if (text.empty() || text.size() > 9 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    out = std::strtoll(text.c_str(), nullptr, 10);
    return out > 0;
}

}  // namespace

std::optional<int> runTiersCommand(int argc, char** argv) {
    if (argc < 3 || std::string_view(argv[1]) != "check") return std::nullopt;
    bool asked = false;
    for (int i = 2; i < argc && std::string_view(argv[i]) != "--"; ++i) {
        asked = asked || std::string_view(argv[i]) == "--against-tiers";
    }
    if (!asked) return std::nullopt;

    TierProgram program;
    TierOptions options;
    bool json = false;
    modules::CompileSettings settings = commandLineSettings();
    std::string error;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const int first = i;
        std::string value;
        int64_t n = 0;
        const auto takes = [&](const char* name) {
            if (!takeFlagValue(arg, name, i, argc, argv, value, error)) return false;
            if (error.empty() && !number(value, n)) error = "error: " + std::string(name) + " takes a number above 0\n";
            return true;
        };
        if (arg == "--") {
            program.args.assign(argv + i + 1, argv + argc);
            break;
        }
        if (arg == "--help" || arg == "-h") {
            std::fputs(kUsage, stdout);
            return 0;
        }
        if (takeCompileSetting(arg, i, argc, argv, settings, error)) {
            program.flags.insert(program.flags.end(), argv + first, argv + std::min(i + 1, argc));
        } else if (takes("--seeds")) {
            options.seeds = static_cast<uint64_t>(n);
        } else if (takes("--timeout")) {
            options.timeoutMs = n;
        } else if (takes("--search")) {
            options.searchMs = n * 1000;
        } else if (arg == "--no-build") {
            options.build = false;
        } else if (arg == "--no-reduce") {
            options.reduce = false;
        } else if (arg == "--json") {
            json = true;
        } else if (arg == "--against-tiers") {
            continue;
        } else if (!arg.empty() && arg[0] == '-') {
            return fail("error: unknown flag " + arg + " for bronze check --against-tiers\n");
        } else if (program.file.empty()) {
            program.file = arg;
        } else {
            return fail("error: unexpected argument " + arg + "; the program's own go after --\n");
        }
        if (!error.empty()) return fail(error);
    }
    if (program.file.empty()) return fail(std::string("error: missing <file>\n") + kUsage);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(program.file, ec)) return fail("error: cannot read " + program.file + "\n");
    return printTierReports({compareTiers(program, options)}, json);
}

}  // namespace bronze::cli
