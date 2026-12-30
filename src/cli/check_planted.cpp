#include "cli/check_planted.h"

#include "check/js_compare.h"
#include "check/js_export.h"
#include "check/plant.h"
#include "cli/driver_helpers.h"
#include "cli/lower_checked.h"
#include "host/cli_proc.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace bronze::cli {

namespace {

using check::JsFunctionCheck;

// What is wrong may come to no end: neither this nor a program it starts can take more than so much, all together at most twice that.
constexpr size_t kMostBytes = size_t{6} << 30;

void holdMemory() {
#ifdef _WIN32
    const HANDLE job = CreateJobObjectW(nullptr, nullptr);  // for as long as this runs, and those it starts are in it too
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY | JOB_OBJECT_LIMIT_JOB_MEMORY;
    limits.ProcessMemoryLimit = kMostBytes;
    limits.JobMemoryLimit = kMostBytes * 2;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) || !AssignProcessToJobObject(job, GetCurrentProcess())) {
        std::fputs("error: cannot limit the memory of what is run\n", stderr);
        std::exit(1);
    }
#else
    const rlimit most{kMostBytes, kMostBytes};
    if (setrlimit(RLIMIT_AS, &most) != 0) {
        std::fputs("error: cannot limit the memory of what is run\n", stderr);
        std::exit(1);
    }
#endif
}

// Says which change is being compared once one has taken this long, and ends the run: there is something to mend then.
class Watch {
public:
    Watch() : thread_([this] { look(); }) {}
    ~Watch() {
        done_ = true;
        thread_.join();
    }
    void begins(const std::string& what) {
        const std::lock_guard lock(mutex_);
        now_[std::this_thread::get_id()] = {what, std::chrono::steady_clock::now()};
    }
    void ends() {
        const std::lock_guard lock(mutex_);
        now_.erase(std::this_thread::get_id());
    }

private:
    void look() {
        while (!done_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const std::lock_guard lock(mutex_);
            for (const auto& [thread, one] : now_) {
                if (std::chrono::steady_clock::now() - one.second < std::chrono::seconds(5)) continue;
                std::fprintf(stderr, "no end after 5 s:%s\n", one.first.c_str());
                std::fflush(nullptr);
                std::_Exit(1);
            }
        }
    }
    std::mutex mutex_;
    std::map<std::thread::id, std::pair<std::string, std::chrono::steady_clock::time_point>> now_;
    std::atomic<bool> done_{false};
    std::thread thread_;
};

struct Counts {
    size_t planted = 0, different = 0, notShown = 0, notCovered = 0, accepted = 0;
};

struct Tried {
    std::map<std::string, Counts> kinds;
    std::string accepted, written;
};

// What is said of the program now that was not before, at its worst.
JsFunctionCheck::Verdict noticed(const check::JsProgramCheck& before, const check::JsProgramCheck& after) {
    std::map<uint32_t, JsFunctionCheck::Verdict> was;
    for (const JsFunctionCheck& f : before.functions) was[f.function] = f.verdict;
    bool notShown = false, notCovered = before.functions.size() != after.functions.size();
    for (const JsFunctionCheck& f : after.functions) {
        if (const auto it = was.find(f.function); it == was.end() || it->second == f.verdict) continue;
        if (f.verdict == JsFunctionCheck::Different) return JsFunctionCheck::Different;
        notShown = notShown || f.verdict == JsFunctionCheck::NotShown;
        notCovered = notCovered || f.verdict == JsFunctionCheck::NotCovered;
    }
    return notShown ? JsFunctionCheck::NotShown : notCovered ? JsFunctionCheck::NotCovered : JsFunctionCheck::Same;
}

Tried tryOne(const std::string& path, const Host& host, size_t count, uint64_t seed, bool write, Watch& watch) {
    Tried out;
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions options;
    options.settings = commandLineSettings();
    options.moduleRoots = host.roots;
    const LoweredProgram lowered = lowerChecked(path, options, sources, diags, std::nullopt, host.globals);
    if (!lowered.il) return out;
    const check::JsProgramCheck before = check::compareWithSource(*lowered.source, *lowered.il);

    // Each instruction of a function that is the same as its source is as likely as another.
    std::vector<uint32_t> among;
    for (const JsFunctionCheck& f : before.functions) {
        if (f.verdict != JsFunctionCheck::Same || !f.settled) continue;
        for (const il::Block& b : lowered.il->functions[f.function].blocks) among.insert(among.end(), b.instructions.size(), f.function);
    }
    if (among.empty()) return out;
    if (write) out.written = "; program\t" + path + "\n" + check::exportFunctions(*lowered.source, *lowered.il);

    std::mt19937_64 random(seed);
    for (size_t i = 0; i < count; ++i) {
        const uint64_t one = random();
        const check::PlantedAt at{among[one % among.size()], one >> 32};
        il::Module changed = *lowered.il;
        const check::Planted planted = check::plant(changed, at);
        if (planted.kind.empty()) continue;
        const std::string line = "\t" + path + "\t" + at.text() + "\t" + planted.kind + "\t" + planted.what + "\n";
        Counts& counts = out.kinds[planted.kind];
        ++counts.planted;
        if (write) {
            out.written += "; planted" + line + check::exportFunctions(*lowered.source, changed);
            continue;
        }
        watch.begins(line);
        const JsFunctionCheck::Verdict now = noticed(before, check::compareWithSource(*lowered.source, changed));
        watch.ends();
        switch (now) {
            case JsFunctionCheck::Different: ++counts.different; break;
            case JsFunctionCheck::NotShown: ++counts.notShown; break;
            case JsFunctionCheck::NotCovered: ++counts.notCovered; break;
            case JsFunctionCheck::Same:
                ++counts.accepted;
                out.accepted += "accepted" + line;
                break;
        }
    }
    return out;
}

}  // namespace

int checkPlanted(const std::vector<std::string>& paths, const Host& host, size_t count, uint64_t seed, const std::string& to) {
    holdMemory();
    std::vector<Tried> tried(paths.size());
    {
        Watch watch;
        atOnce(paths.size(), [&](size_t i) { tried[i] = tryOne(paths[i], host, count, seed + i, !to.empty(), watch); });
    }
    if (!to.empty()) {
        std::ofstream out(to, std::ios::binary);
        for (const Tried& t : tried) out << t.written;
        out.flush();
        if (!out) std::fprintf(stderr, "error: cannot write '%s'\n", to.c_str());
        return out ? 0 : 1;
    }
    std::map<std::string, Counts> kinds;
    Counts all;
    const auto add = [](Counts& to_, const Counts& c) {
        to_.planted += c.planted;
        to_.different += c.different;
        to_.notShown += c.notShown;
        to_.notCovered += c.notCovered;
        to_.accepted += c.accepted;
    };
    for (const Tried& t : tried) {
        std::fputs(t.accepted.c_str(), stdout);
        for (const auto& [kind, counts] : t.kinds) {
            add(kinds[kind], counts);
            add(all, counts);
        }
    }
    const auto line = [](const std::string& kind, const Counts& c) {
        std::printf("%-30s %7zu planted: %7zu different, %6zu not shown, %6zu not covered, %6zu accepted\n", kind.c_str(), c.planted, c.different,
                    c.notShown, c.notCovered, c.accepted);
    };
    for (const auto& [kind, counts] : kinds) line(kind, counts);
    line("in all", all);
    return 0;
}

int runPlanted(const std::string& bronze, const std::string& accepted, const std::string& folder) {
    holdMemory();
    std::ifstream in(accepted, std::ios::binary);
    std::vector<std::vector<std::string>> lines;  // accepted, file, change, kind, what
    for (std::string line; std::getline(in, line);) {
        std::istringstream text(line);
        std::vector<std::string> parts;
        for (std::string part; std::getline(text, part, '\t');) parts.push_back(part);
        if (parts.size() == 5 && parts[0] == "accepted") lines.push_back(std::move(parts));
    }
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);

    std::vector<std::string> said(lines.size());
    std::atomic<size_t> next{0};
    const auto some = [&] {
        for (size_t i; (i = next++) < lines.size();) {
            const std::string program = std::filesystem::absolute(std::filesystem::path(folder) / (std::to_string(i) + ".exe")).make_preferred().string();
            const auto built = [&](const std::string& change) {
                host::ProcOptions options;
                options.timeoutMs = 60'000;
                return host::execProcess({bronze, "build", lines[i][1], "-o", program, "--planted", change}, options).exitCode == 0;
            };
            // What it prints and how it ends
            const auto ran = [&]() -> std::string {
                host::ProcOptions options;
                options.timeoutMs = 3'000;
                const host::ProcResult r = host::execProcess({program}, options);
                return r.timedOut ? "no end" : r.stdoutText + "\nexit " + std::to_string(r.exitCode);
            };
            // One that does something else each time says nothing. Such a one may go by a coin.
            std::set<std::string> before;
            if (built("none")) {
                for (int n = 0; n < 6; ++n) before.insert(ran());
            }
            said[i] = before.size() != 1 ? "unsteady" : !built(lines[i][2]) ? "not built" : ran() == *before.begin() ? "unseen" : "MISSED";
            if (said[i] == "MISSED" && built("none")) {
                for (int n = 0; n < 40 && before.size() == 1; ++n) before.insert(ran());
                if (before.size() != 1) said[i] = "unsteady";
            }
            std::error_code gone;
            for (const char* ending : {".exe", ".dll"}) std::filesystem::remove(std::filesystem::path(program).replace_extension(ending), gone);
        }
    };
    std::vector<std::thread> others;
    for (int t = 1; t < 4; ++t) others.emplace_back(some);
    some();
    for (std::thread& t : others) t.join();

    std::map<std::string, size_t> counts;
    for (size_t i = 0; i < lines.size(); ++i) {
        ++counts[said[i]];
        std::printf("%s\t%s\t%s\t%s\t%s\n", said[i].c_str(), lines[i][1].c_str(), lines[i][2].c_str(), lines[i][3].c_str(), lines[i][4].c_str());
    }
    for (const auto& [what, n] : counts) std::printf("%zu %s\n", n, what.c_str());
    return counts.contains("MISSED") ? 1 : 0;
}

}  // namespace bronze::cli
