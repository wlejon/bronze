#include "cli/check_source_cmd.h"

#include "check/js_compare.h"
#include "check/js_export.h"
#include "cli/driver_helpers.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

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

Checked checkOne(const std::string& path, bool write) {
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions options;
    options.settings = commandLineSettings();
    const auto source = modules::loadProgram(path, sources, diags, options);
    if (!source) return {std::nullopt, diags.render(sources), {}};
    const auto inferred = types::inferModule(*source, diags, nullptr);
    if (diags.hasErrors() || !inferred) return {std::nullopt, diags.render(sources), {}};
    const auto lowered = lower::lowerModule(*source, diags, &*inferred, nullptr, &sources);
    if (diags.hasErrors() || !lowered) return {std::nullopt, diags.render(sources), {}};
    if (write) return {check::JsProgramCheck{}, {}, check::exportFunctions(*source, *lowered)};
    return {check::compareWithSource(*source, *lowered), {}, {}};
}

// `work` for each number under `count`, on a few threads.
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

int dispatchCheckSourceArgs(int argc, char** argv) {
    std::vector<std::string> paths;
    std::string only, to;
    bool all = false, folder = false, scripts = false;
    size_t atLeast = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        std::error_code ec;
        if (arg == "--all") {
            all = true;
        } else if (arg == "--fn" && i + 1 < argc) {
            only = argv[++i];
        } else if (arg == "--export" && i + 1 < argc) {
            to = argv[++i];
        } else if (arg == "--scripts") {
            scripts = true;
        } else if (scripts && std::filesystem::is_directory(arg, ec)) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(arg, ec)) {
                if (entry.path().extension() == ".js") paths.push_back(entry.path().generic_string());
            }
        } else if (arg == "--at-least" && i + 1 < argc) {
            atLeast = std::strtoull(argv[++i], nullptr, 10);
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
        std::fputs("usage: bronze check-source <file.js or folder>... [--all] [--fn <name>] [--at-least <n>] [--export <file>]\n", stderr);
        return 1;
    }
    std::sort(paths.begin(), paths.end());
    if (scripts) return writeScripts(paths, to);
    std::vector<Checked> checked(paths.size());
    atOnce(paths.size(), [&](size_t i) { checked[i] = checkOne(paths[i], !to.empty()); });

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

    size_t count[4] = {}, functions = 0, refused = 0;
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
    if (refused != 0 && folder) std::printf("%zu programs do not compile\n", refused);
    if (count[Function::Same] < atLeast) {
        std::printf("fewer than the %zu there should be are the same as the source\n", atLeast);
        return 1;
    }
    return count[Function::Different] == 0 && (refused == 0 || folder) ? 0 : 1;
}

}  // namespace bronze::cli
