#include "cli/check_source_cmd.h"

#include "check/js_compare.h"
#include "check/js_export.h"
#include "check/js_import.h"
#include "cli/check_planted.h"
#include "cli/driver_helpers.h"
#include "cli/lower_checked.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace bronze::cli {

namespace {

using Function = check::JsFunctionCheck;

struct Checked {
    std::optional<check::JsProgramCheck> functions;
    std::string refused;  // why the program does not compile
    std::string written;  // the functions, if they are to be written out
};

// `simple`: what formal/ lowered the program's functions to, that they are to be instead.
Checked checkOne(const std::string& path, bool write, const std::optional<std::string>& simple, const Host& host) {
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions options;
    options.settings = commandLineSettings();
    options.moduleRoots = host.roots;
    const LoweredProgram lowered = lowerChecked(path, options, sources, diags, simple, host.globals);
    if (!lowered.il) return {std::nullopt, simple ? path + ": " + diags.render(sources) : diags.render(sources), {}};
    if (write) return {check::JsProgramCheck{}, {}, check::exportFunctions(*lowered.source, *lowered.il)};
    return {check::compareWithSource(*lowered.source, *lowered.il), {}, {}};
}

// Each file as a classic script, as it is and in strict mode.
int writeScripts(const std::vector<std::string>& paths, const std::string& to) {
    std::vector<std::string> written(paths.size());
    atOnce(paths.size(), [&](size_t i) {
        std::ifstream in(paths[i], std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        if (in) written[i] = check::exportScript(paths[i], text.str(), false) + check::exportScript(paths[i], text.str(), true);
    });
    std::ofstream out(to, std::ios::binary);
    for (size_t i = 0; i < paths.size(); ++i) {
        if (written[i].empty()) {
            std::fprintf(stderr, "error: cannot read '%s'\n", paths[i].c_str());
            return 1;
        }
        out << written[i];
    }
    out.flush();
    if (!out) std::fprintf(stderr, "error: cannot write '%s' (--scripts needs --export <file>)\n", to.c_str());
    return out ? 0 : 1;
}

}  // namespace

void atOnce(size_t count, const std::function<void(size_t)>& work) {
    std::atomic<size_t> next{0};
    const auto some = [&] {
        for (size_t i; (i = next++) < count;) work(i);
    };
    std::vector<std::thread> others;
    const size_t threads = std::min<size_t>({count, 8, std::max(1u, std::thread::hardware_concurrency() / 4)});
    for (size_t t = 1; t < threads; ++t) others.emplace_back(some);
    some();
    for (std::thread& t : others) t.join();
}

int dispatchCheckSourceArgs(int argc, char** argv) {
    std::vector<std::string> paths;
    std::string only, to, simple;
    bool all = false, folder = false, scripts = false;
    size_t atLeast = 0, plants = 0;
    uint64_t seed = 1;
    Host host;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        std::error_code ec;
        if (arg == "--all") {
            all = true;
        } else if (arg == "--fn" && i + 1 < argc) {
            only = argv[++i];
        } else if (arg == "--export" && i + 1 < argc) {
            to = argv[++i];
        } else if (arg == "--lowered" && i + 1 < argc) {
            simple = argv[++i];
        } else if (arg == "--host-globals" && i + 1 < argc) {
            if (std::string why; !loadHostGlobals(argv[++i], host.globals, why)) {
                std::fputs(why.c_str(), stderr);
                return 1;
            }
        } else if (arg == "--module-root" && i + 1 < argc) {
            const std::string root = argv[++i];
            const size_t eq = root.find('=');
            if (eq == std::string::npos) {
                std::fputs("error: --module-root requires <prefix>=<path>\n", stderr);
                return 1;
            }
            host.roots.push_back({root.substr(0, eq), root.substr(eq + 1)});
        } else if (arg == "--scripts") {
            scripts = true;
        } else if (scripts && std::filesystem::is_directory(arg, ec)) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(arg, ec)) {
                if (entry.path().extension() == ".js") paths.push_back(entry.path().generic_string());
            }
        } else if (arg == "--at-least" && i + 1 < argc) {
            atLeast = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--plant" && i + 1 < argc) {
            plants = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg == "--run-planted" && i + 2 < argc) {
            return runPlanted(std::filesystem::absolute(argv[0]).make_preferred().string(), argv[i + 1], argv[i + 2]);
        } else if (arg == "--seed" && i + 1 < argc) {
            seed = std::strtoull(argv[++i], nullptr, 10);
        } else if (arg.starts_with("-")) {
            std::fprintf(stderr, "error: unexpected argument '%s' for check-source\n", arg.c_str());
            return 1;
        } else if (std::filesystem::is_directory(arg, ec)) {
            folder = true;
            for (const auto& entry : std::filesystem::directory_iterator(arg, ec)) {
                if (entry.path().extension() == ".js") paths.push_back(entry.path().generic_string());
            }
        } else {
            paths.push_back(arg);
        }
    }
    if (paths.empty()) {
        std::fputs("usage: bronze check-source <file.js or folder>... [--all] [--fn <name>] [--at-least <n>] [--export <file>] [--lowered <file>] [--plant <n> [--seed <n>]] [--host-globals <file>] [--module-root <prefix>=<path>]\n", stderr);
        return 1;
    }
    std::sort(paths.begin(), paths.end());
    if (scripts) return writeScripts(paths, to);
    if (plants != 0) return checkPlanted(paths, host, plants, seed, to);
    std::vector<Checked> checked(paths.size());
    if (simple.empty()) {
        atOnce(paths.size(), [&](size_t i) { checked[i] = checkOne(paths[i], !to.empty(), std::nullopt, host); });
    } else {
        // One program for each file, in their order.
        const std::optional<std::string> text = contentsOf(simple);
        if (!text) {
            std::fprintf(stderr, "error: cannot read '%s'\n", simple.c_str());
            return 1;
        }
        const std::vector<std::string_view> programs = check::importedPrograms(*text);
        if (programs.size() != paths.size()) {
            std::fprintf(stderr, "error: %zu programs in '%s' for %zu files\n", programs.size(), simple.c_str(), paths.size());
            return 1;
        }
        atOnce(paths.size(), [&](size_t i) { checked[i] = checkOne(paths[i], !to.empty(), std::string(programs[i]), host); });
    }

    if (!to.empty()) {
        std::ofstream out(to, std::ios::binary);
        for (size_t i = 0; i < paths.size(); ++i) {
            if (checked[i].functions) out << "; " << paths[i] << "\n" << checked[i].written;
            else if (!folder) std::fputs(checked[i].refused.c_str(), stderr);
        }
        out.flush();
        if (!out) std::fprintf(stderr, "error: cannot write '%s'\n", to.c_str());
        return out ? 0 : 1;
    }

    size_t count[4] = {}, functions = 0, refused = 0, unsettled = 0;
    std::map<std::string, size_t> reasons;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (!checked[i].functions) {
            ++refused;
            // Among a folder's there may be programs that are not to compile.
            if (!folder) std::fputs(checked[i].refused.c_str(), stderr);
            continue;
        }
        for (const Function& f : checked[i].functions->functions) {
            if (!only.empty() && f.name != only) continue;
            ++functions;
            ++count[f.verdict];
            unsettled += f.verdict == Function::Same && !f.settled;
            const bool wrong = f.verdict == Function::Different || f.verdict == Function::NotShown;
            if (f.verdict == Function::NotCovered) ++reasons[f.why];
            if (!wrong && !all && only.empty()) continue;
            static constexpr const char* kVerdicts[] = {"same", "not covered", "DIFFERENT", "not shown"};
            std::printf("%s%s%s: %s%s%s (%zu states, %zu operations)\n", paths.size() > 1 ? paths[i].c_str() : "", paths.size() > 1 ? ": " : "",
                        f.name.c_str(), kVerdicts[f.verdict], f.why.empty() ? "" : ": ", f.why.c_str(), f.states, f.events);
        }
    }
    std::vector<std::pair<size_t, std::string>> most;
    for (const auto& [why, n] : reasons) most.push_back({n, why});
    std::sort(most.rbegin(), most.rend());
    for (size_t i = 0; i < most.size() && i < 25; ++i) std::printf("%6zu not covered: %s\n", most[i].first, most[i].second.substr(0, 160).c_str());
    std::printf("%zu functions: %zu the same as the source, %zu not covered, %zu not shown, %zu different\n", functions, count[Function::Same],
                count[Function::NotCovered], count[Function::NotShown], count[Function::Different]);
    if (unsettled != 0) std::printf("%zu of the same are written in one that is not, so that what they take for granted of the scopes around them was not looked at\n", unsettled);
    if (refused != 0 && folder) std::printf("%zu programs do not compile\n", refused);
    if (count[Function::Same] < atLeast) {
        std::printf("fewer than the %zu there should be are the same as the source\n", atLeast);
        return 1;
    }
    return count[Function::Different] == 0 && (refused == 0 || folder) ? 0 : 1;
}

}  // namespace bronze::cli
