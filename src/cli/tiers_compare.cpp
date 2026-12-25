#include "cli/tiers_compare.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

#include "cli/debug_json.h"
#include "cli/driver_helpers.h"
#include "cli/tiers_reduce.h"
#include "host/cli_proc.h"
#include "host/cli_sys.h"
#include "lex/lexer.h"
#include "modules/json_file.h"
#include "parse/parser.h"
#include "parse/source_options.h"

namespace bronze::cli {

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr size_t kAtOnce = 4;
constexpr size_t kMaxShown = 200;
constexpr size_t kMaxLinesPrinted = 60;

const char* howItRan(TierVariant v) {
    switch (v) {
        case TierVariant::Interpreted: return "interpreted";
        case TierVariant::Optimized: return "optimized early";
        case TierVariant::Usual: return "run as usual";
        case TierVariant::Compiled: return "built";
    }
    return "";
}

struct Ask {
    std::string file;
    TierVariant variant = TierVariant::Interpreted;
    uint64_t seed = 1;
    std::string skipPath;
    std::string listPath;
};

struct Outcome {
    int exitCode = 0;
    bool timedOut = false;
    std::string output;  // what is compared
    std::string errors;
    std::string failed;  // why it did not run at all
    int64_t ms = 0;

    bool endedAs(const Outcome& o) const { return timedOut == o.timedOut && (timedOut || exitCode == o.exitCode); }
    bool sameAs(const Outcome& o) const { return failed == o.failed && endedAs(o) && output == o.output; }
};

std::string firstLine(const std::string& text) {
    std::istringstream in(text);
    std::string line;
    while (line.empty() && std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
    }
    return line;
}

std::string shortened(std::string text) {
    if (text.size() <= kMaxShown) return text;
    text.resize(kMaxShown);
    return text + "...";
}

// How the tests ended, a line each, without how long they took.
std::string testOutcomes(const fs::path& events) {
    std::ifstream in(events, std::ios::binary);
    std::string out;
    for (std::string line; std::getline(in, line);) {
        std::string error;
        const json::ValuePtr e = json::parse(modules::jsonUnits(line), error);
        if (!e || e->kind != json::Value::Kind::Object) continue;
        const std::string type = modules::jsonText(modules::jsonMember(*e, "type"));
        if (type == "uncaught") {
            out += "uncaught: " + firstLine(modules::jsonText(modules::jsonMember(*e, "text"))) + "\n";
            continue;
        }
        if (type != "pass" && type != "fail" && type != "skip" && type != "todo") continue;
        std::string name;
        if (const json::Value* names = modules::jsonMember(*e, "name")) {
            for (const auto& n : names->elements) name += (name.empty() ? "" : " > ") + modules::jsonText(n.get());
        }
        out += type + ": " + name;
        if (const json::Value* thrown = modules::jsonMember(*e, "error")) {
            out += ": " + firstLine(modules::jsonText(modules::jsonMember(*thrown, "message")));
        }
        out += "\n";
    }
    return out;
}

// Runs the program, and keeps what that needs in a folder of its own.
class Runner {
public:
    Runner(const TierProgram& program, int64_t runTimeoutMs)
        : timeoutMs(runTimeoutMs), program_(program), exe_(host::ownExecutablePath()) {
        std::error_code ec;
        folder_ = fs::temp_directory_path(ec) / ("bronze-tiers-" + stamp());
        fs::create_directories(folder_, ec);
        if (ec) error = "cannot make the folder " + folder_.string() + ": " + ec.message();
    }
    ~Runner() {
        std::error_code ec;
        fs::remove_all(folder_, ec);
    }
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;

    static std::string stamp() {
        return std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
    }

    fs::path fresh(const char* name) { return folder_ / (name + std::to_string(++count_)); }

    std::vector<Outcome> run(const std::vector<Ask>& asks) {
        std::vector<Outcome> out(asks.size());
        for (size_t from = 0; from < asks.size(); from += kAtOnce) {
            runSome(asks, from, std::min(asks.size(), from + kAtOnce), out);
        }
        return out;
    }
    Outcome runOne(const Ask& ask) { return run({ask}).front(); }

    std::string error;
    int64_t timeoutMs;

private:
    struct Started {
        std::vector<std::string> argv;
        host::ProcOptions options;
        fs::path folder;  // of the built program
        fs::path events;
        bool keep = false;
        uint64_t id = 0;
    };

    void runSome(const std::vector<Ask>& asks, size_t from, size_t to, std::vector<Outcome>& out) {
        std::vector<Started> started(to - from);
        for (size_t i = from; i < to; ++i) {
            const Ask& ask = asks[i];
            Started& s = started[i - from];
            const char* tiers = ask.variant == TierVariant::Interpreted ? "0"
                                : ask.variant == TierVariant::Optimized ? "2"
                                                                        : "1";
            // Each run compiles for itself: code another made could be kept
            // from before a function was to be left alone.
            s.options.envOverrides = {{"BRONZE_TIERS", tiers},
                                      {"BRONZE_TIERS_SKIP", ask.skipPath},
                                      {"BRONZE_TIERS_LIST", ask.listPath},
                                      {"BRONZE_RANDOM_SEED", std::to_string(ask.seed)},
                                      {"BRONZE_NO_CACHE", "1"}};
            s.options.timeoutMs = timeoutMs;
            if (ask.variant == TierVariant::Compiled) startBuild(ask, s);
        }
        for (size_t i = from; i < to; ++i) {
            const Ask& ask = asks[i];
            Started& s = started[i - from];
            if (ask.variant != TierVariant::Compiled) {
                s.argv = {exe_};
                if (program_.test) {
                    s.events = fresh("events");
                    s.argv.insert(s.argv.end(), {"test", "--worker", s.events.string(), "--plain"});
                } else {
                    s.argv.push_back("run");
                }
                s.argv.insert(s.argv.end(), program_.flags.begin(), program_.flags.end());
                s.argv.push_back(ask.file);
                if (!program_.args.empty()) s.argv.push_back("--");
            } else if (s.id != 0) {
                const host::ProcResult built = host::waitProcess(s.id);
                if (!built.spawnError.empty() || built.timedOut || built.exitCode != 0) {
                    out[i].failed = built.timedOut ? "the build did not end in time"
                                                   : firstLine(built.spawnError + built.stderrText + built.stdoutText);
                    if (out[i].failed.empty()) out[i].failed = "the build ended with code " + std::to_string(built.exitCode);
                    s.argv.clear();
                    if (s.keep) built_.erase(s.folder.string());
                }
            }
        }
        const Clock::time_point start = Clock::now();
        for (Started& s : started) {
            if (s.argv.empty()) continue;
            s.argv.insert(s.argv.end(), program_.args.begin(), program_.args.end());
            s.id = host::spawnProcess(s.argv, s.options);
        }
        for (size_t i = from; i < to; ++i) {
            Started& s = started[i - from];
            if (!s.argv.empty()) {
                host::ProcResult r = host::waitProcess(s.id);
                out[i].ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
                out[i].exitCode = r.exitCode;
                out[i].timedOut = r.timedOut;
                out[i].failed = r.spawnError;
                out[i].output = std::move(r.stdoutText);
                out[i].errors = std::move(r.stderrText);
                if (!s.events.empty()) out[i].output += testOutcomes(s.events);
            }
            std::error_code ec;
            if (!s.folder.empty() && !s.keep) fs::remove_all(s.folder, ec);
        }
    }

    // Starts the build, or finds the program of an earlier one of the same.
    void startBuild(const Ask& ask, Started& s) {
        s.keep = ask.file == program_.file && ask.skipPath.empty() && ask.listPath.empty();
        if (s.keep && !built_.empty()) {
            s.folder = *built_.begin();
            s.argv = {(s.folder / "program.exe").string()};
            return;
        }
        s.folder = fresh("built");
        std::error_code ec;
        fs::create_directories(s.folder, ec);
        const std::string output = (s.folder / "program.exe").string();
        std::vector<std::string> build = {exe_, "build"};
        build.insert(build.end(), program_.flags.begin(), program_.flags.end());
        build.insert(build.end(), {ask.file, "-o", output});
        s.argv = {output};
        s.id = host::spawnProcess(build, s.options);
        if (s.keep) built_.insert(s.folder.string());
    }

    const TierProgram& program_;
    std::string exe_;
    fs::path folder_;
    std::set<std::string> built_;  // of the program whole: at most one
    size_t count_ = 0;
};

std::vector<std::string> linesOf(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(std::move(l));
    }
    return out;
}

std::string describeEnd(const Outcome& o, int64_t timeoutMs) {
    if (o.timedOut) return "did not end in " + std::to_string(timeoutMs) + " ms";
    std::string out = "ended with code " + std::to_string(o.exitCode);
    if (const std::string why = firstLine(o.errors); o.exitCode != 0 && !why.empty()) out += " (" + shortened(why) + ")";
    return out;
}

std::string describeDifference(const Outcome& right, const Outcome& wrong, TierVariant variant, int64_t timeoutMs) {
    const std::string how = howItRan(variant);
    std::string out;
    const std::vector<std::string> a = linesOf(right.output);
    const std::vector<std::string> b = linesOf(wrong.output);
    size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) ++i;
    if (i < a.size() || i < b.size()) {
        const auto shown = [&](const std::vector<std::string>& lines) {
            return i < lines.size() ? shortened(lines[i]) : std::string("(nothing more)");
        };
        out = "line " + std::to_string(i + 1) + " of the output:\n  interpreted: " + shown(a) + "\n  " + how + ": " +
              shown(b) + "\n";
    }
    if (!right.endedAs(wrong)) {
        out += "interpreted, it " + describeEnd(right, timeoutMs) + "; " + how + ", it " + describeEnd(wrong, timeoutMs) + "\n";
    }
    return out.empty() ? "the output differs in how its lines end\n" : out;
}

struct Listed {
    std::string compiled;
    TierFunction function;
};

std::vector<Listed> readList(const fs::path& path) {
    std::vector<Listed> out;
    std::set<std::string> seen;
    std::string text;
    readFile(path.string(), text);
    for (const std::string& line : linesOf(text)) {
        const size_t a = line.find('\t');
        const size_t b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos) continue;
        Listed l{line.substr(0, a), {line.substr(a + 1, b - a - 1), line.substr(b + 1)}};
        if (seen.insert(l.compiled).second) out.push_back(std::move(l));
    }
    return out;
}

class Search {
public:
    Search(Runner& runner, const TierProgram& program, TierReport& report, const Outcome& right, const Outcome& wrong,
           int64_t searchMs)
        : runner_(runner), program_(program), report_(report), right_(right), wrong_(wrong), searchMs_(searchMs) {}

    // True when the difference is there every time.
    bool blame() {
        const fs::path list = runner_.fresh("list");
        Ask ask{program_.file, report_.variant, report_.seed, {}, list.string()};
        const Outcome again = runner_.runOne(ask);
        if (!sameKind(again, right_)) {
            report_.blameNote = "another run the same way did not differ, so the function was not looked for";
            return false;
        }
        const std::vector<Listed> all = readList(list);
        const fs::path skip = runner_.fresh("skip");
        const Clock::time_point end = Clock::now() + std::chrono::milliseconds(searchMs_);
        bool late = false;
        const auto differsWith = [&](const std::vector<size_t>& optimized) {
            if (Clock::now() >= end) {
                late = true;
                return false;
            }
            std::vector<char> on(all.size());
            for (const size_t i : optimized) on[i] = 1;
            {
                std::ofstream out(skip, std::ios::binary | std::ios::trunc);
                for (size_t i = 0; i < all.size(); ++i) {
                    if (on[i] == 0) out << all[i].compiled << '\n';
                }
            }
            return sameKind(runner_.runOne({program_.file, report_.variant, report_.seed, skip.string(), {}}), right_);
        };
        if (all.empty() || differsWith({})) {
            report_.blameNote = "it differs with none of the program's functions optimized, so it is not the optimized "
                                "code of one of them";
            return true;
        }
        const std::vector<size_t> blamed = reduceList(all.size(), differsWith);
        for (const size_t i : blamed) report_.blamed.push_back(all[i].function);
        if (late) report_.blameNote = "the time for the search ran out: it may be fewer of these";
        else if (blamed.size() > 1) report_.blameNote = "it differs only when all of these are optimized";
        return true;
    }

    void reduce() {
        std::string text;
        if (!readFile(program_.file, text)) {
            report_.reduceNote = "cannot read " + program_.file;
            return;
        }
        // Beside the program, so that its imports find what the program's do.
        const fs::path original(program_.file);
        const fs::path tried = beside(original, ".tiers-" + Runner::stamp());
        const Clock::time_point end = Clock::now() + std::chrono::milliseconds(searchMs_);
        const int64_t usualTimeout = runner_.timeoutMs;
        // A cut loop may never end; no part of a program should take much
        // longer than the whole did.
        runner_.timeoutMs = std::min(usualTimeout, 2000 + 4 * std::max(right_.ms, wrong_.ms));
        const bool parseFirst = parses(text);
        bool late = false;
        std::string failure;
        const auto holds = [&](const std::string& some) {
            if (!failure.empty()) return false;
            if (Clock::now() >= end) {
                late = true;
                return false;
            }
            if (parseFirst && !parses(some)) return false;
            {
                std::ofstream out(tried, std::ios::binary | std::ios::trunc);
                out << some;
                out.close();
                if (!out) {
                    failure = "cannot write " + tried.string();
                    return false;
                }
            }
            const std::vector<Outcome> both =
                runner_.run({{tried.string(), TierVariant::Interpreted, report_.seed, {}, {}},
                             {tried.string(), report_.variant, report_.seed, {}, {}}});
            return both[0].failed.empty() && both[0].endedAs(right_) && sameKind(both[1], both[0]);
        };
        const bool whole = holds(text);
        const std::string smallest = whole ? reduceLines(text, holds) : std::string();
        std::error_code ec;
        fs::remove(tried, ec);
        runner_.timeoutMs = usualTimeout;
        if (!failure.empty()) {
            report_.reduceNote = failure;
            return;
        }
        if (!whole) {
            report_.reduceNote = "a copy of the program under another name does not differ, so it was not cut";
            return;
        }
        const fs::path kept = beside(original, ".tiers-smallest");
        {
            std::ofstream out(kept, std::ios::binary | std::ios::trunc);
            out << smallest;
            out.close();
            if (!out) report_.reduceNote = "cannot write " + kept.string();
            else report_.smallestFile = kept.generic_string();
        }
        report_.smallest = smallest;
        if (late) report_.reduceNote = "the time for cutting ran out: it may get smaller";
    }

private:
    // Whether `o` differs from the interpreter's as the difference looked for
    // does. A program cut to one that fails in a new way is another matter.
    bool sameKind(const Outcome& o, const Outcome& right) const {
        return o.failed.empty() && o.endedAs(wrong_) && !o.sameAs(right);
    }

    static fs::path beside(const fs::path& original, const std::string& more) {
        fs::path name = original.stem();
        name += more;
        name += original.extension();
        return original.parent_path() / name;
    }

    bool parses(const std::string& text) const {
        SourceBuffer buffer(program_.file, text);
        DiagnosticSink diags;
        SourceOptions options;
        const bool jsx = isJsxPath(program_.file);
        if (jsx) applyJsxPragmas(buffer.text(), options.jsx);
        Lexer lexer(buffer, diags);
        lexer.setJsx(jsx, Parser::isTypeScriptPath(program_.file));
        std::vector<Token> tokens = lexer.lex();
        if (diags.hasErrors()) return false;
        Parser parser(std::move(tokens), diags);
        parser.setSourceOptions(options, &buffer);
        return parser.parseModule(program_.file) != nullptr && !diags.hasErrors();
    }

    Runner& runner_;
    const TierProgram& program_;
    TierReport& report_;
    const Outcome& right_;
    const Outcome& wrong_;
    int64_t searchMs_;
};

std::string reportJson(const TierReport& r) {
    JsonObject o;
    o.text("file", r.file).flag("ok", r.ok());
    if (!r.error.empty()) o.text("error", r.error);
    if (!r.ended.empty()) o.text("ended", r.ended);
    if (!r.notBuilt.empty()) o.text("notBuilt", r.notBuilt);
    if (!r.differs) return o.str();
    std::vector<std::string> functions;
    for (const TierFunction& f : r.blamed) {
        functions.push_back(JsonObject().text("name", f.name).text("place", f.place).str());
    }
    o.text("differsWhen", howItRan(r.variant)).number("seed", r.seed).text("difference", r.difference);
    o.raw("functions", jsonArray(functions));
    if (!r.blameNote.empty()) o.text("functionsNote", r.blameNote);
    if (!r.smallestFile.empty()) o.text("smallestFile", r.smallestFile);
    if (!r.smallest.empty()) o.text("smallest", r.smallest);
    if (!r.reduceNote.empty()) o.text("smallestNote", r.reduceNote);
    return o.str();
}

void printReport(const TierReport& r) {
    if (!r.error.empty()) {
        std::printf("FAIL  %s: %s\n", r.file.c_str(), r.error.c_str());
        return;
    }
    if (!r.differs) std::printf("ok    %s: the same in every tier\n", r.file.c_str());
    else std::printf("FAIL  %s differs %s, with seed %llu\n%s", r.file.c_str(), howItRan(r.variant),
                     static_cast<unsigned long long>(r.seed), r.difference.c_str());
    if (!r.differs && !r.ended.empty()) std::printf("it %s in each\n", r.ended.c_str());
    if (!r.notBuilt.empty()) std::printf("not built, so that is not compared: %s\n", r.notBuilt.c_str());
    if (!r.differs) return;
    for (const TierFunction& f : r.blamed) {
        std::printf("the optimized code of %s is to blame%s%s\n", f.name.empty() ? "a function without a name" : f.name.c_str(),
                    f.place.empty() ? "" : ", at ", f.place.c_str());
    }
    if (!r.blameNote.empty()) std::printf("%s\n", r.blameNote.c_str());
    if (!r.smallest.empty()) {
        const std::vector<std::string> lines = linesOf(r.smallest);
        std::printf("%zu lines are enough%s%s\n", lines.size(), r.smallestFile.empty() ? "" : ": ", r.smallestFile.c_str());
        for (size_t i = 0; i < lines.size() && i < kMaxLinesPrinted; ++i) std::printf("  %s\n", lines[i].c_str());
        if (lines.size() > kMaxLinesPrinted) std::printf("  ...\n");
    }
    if (!r.reduceNote.empty()) std::printf("%s\n", r.reduceNote.c_str());
}

}  // namespace

TierReport compareTiers(const TierProgram& program, const TierOptions& options) {
    TierReport report;
    report.file = program.file;
    Runner runner(program, options.timeoutMs);
    if (!runner.error.empty()) {
        report.error = runner.error;
        return report;
    }
    bool build = options.build && !program.test;
    for (uint64_t seed = 1; seed <= options.seeds; ++seed) {
        std::vector<Ask> asks;
        const auto ask = [&](TierVariant v) { asks.push_back({program.file, v, seed, {}, {}}); };
        ask(TierVariant::Interpreted);
        ask(TierVariant::Optimized);
        ask(TierVariant::Usual);
        if (seed == 1) ask(TierVariant::Interpreted);
        if (build) ask(TierVariant::Compiled);
        const std::vector<Outcome> ran = runner.run(asks);
        const Outcome& right = ran.front();
        if (!right.failed.empty() || right.timedOut) {
            report.error = right.failed.empty() ? "interpreted, it " + describeEnd(right, options.timeoutMs) : right.failed;
            return report;
        }
        if (seed == 1 && !ran[3].sameAs(right)) {
            report.error = "two interpreted runs of it differ, so there is nothing to compare the others with (does it "
                           "print times, or what order things finished in?)\n" +
                           describeDifference(right, ran[3], TierVariant::Interpreted, options.timeoutMs);
            return report;
        }
        if (right.exitCode != 0) report.ended = describeEnd(right, options.timeoutMs);
        for (size_t i = 1; i < asks.size(); ++i) {
            if (asks[i].variant == TierVariant::Compiled && !ran[i].failed.empty()) {
                report.notBuilt = ran[i].failed;
                build = false;
                continue;
            }
            if (ran[i].sameAs(right)) continue;
            report.differs = true;
            report.variant = asks[i].variant;
            report.seed = seed;
            report.difference = ran[i].failed.empty()
                                    ? describeDifference(right, ran[i], asks[i].variant, options.timeoutMs)
                                    : ran[i].failed + "\n";
            if (!ran[i].failed.empty()) return report;
            if (ran[i].timedOut) {
                report.blameNote = "each try would take that long, so the function was not looked for";
                return report;
            }
            Search search(runner, program, report, right, ran[i], options.searchMs);
            if (search.blame() && options.reduce) search.reduce();
            return report;
        }
    }
    return report;
}

int printTierReports(const std::vector<TierReport>& reports, bool json) {
    const bool ok = std::all_of(reports.begin(), reports.end(), [](const TierReport& r) { return r.ok(); });
    if (json) {
        std::vector<std::string> each;
        for (const TierReport& r : reports) each.push_back(reportJson(r));
        std::printf("%s\n", JsonObject().flag("ok", ok).raw("files", jsonArray(each)).str().c_str());
    } else {
        for (const TierReport& r : reports) printReport(r);
    }
    std::fflush(stdout);
    return ok ? 0 : 1;
}

}  // namespace bronze::cli
