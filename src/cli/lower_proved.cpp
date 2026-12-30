#include "cli/lower_proved.h"

#include "check/js_export.h"
#include "check/js_import.h"
#include "host/cli_proc.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>

namespace bronze::cli {

namespace {

namespace fs = std::filesystem;

// bronze's own lowering has another to fall back on, and is given up sooner.
constexpr int64_t kFirstMs = 60'000;
constexpr int64_t kSecondMs = 600'000;

// A folder for what is written, gone with it.
class Folder {
public:
    Folder() {
        std::error_code ec;
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path(ec) / ("bronze-proved-" + std::to_string(stamp));
        made_ = fs::create_directory(path_, ec);
    }
    ~Folder() {
        std::error_code ec;
        if (made_) fs::remove_all(path_, ec);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
    std::string file(const char* name) const { return (path_ / name).string(); }

private:
    fs::path path_;
    bool made_ = false;
};

bool write(const std::string& to, const std::string& text) {
    std::ofstream out(to, std::ios::binary);
    out << text;
    out.flush();
    return static_cast<bool>(out);
}

// What it said if it did not end well, or nothing.
std::string failed(const std::vector<std::string>& command, int64_t timeoutMs) {
    host::ProcOptions options;
    options.timeoutMs = timeoutMs;
    options.mergeStderr = true;
    // Windows finds no program by a relative path with `/` in it. One without a folder is looked for in PATH.
    std::vector<std::string> found = command;
    if (const fs::path program = command[0]; program.has_parent_path()) found[0] = fs::absolute(program).make_preferred().string();
    const host::ProcResult r = host::execProcess(found, options);
    if (!r.spawnError.empty()) return "cannot run '" + command[0] + "': " + r.spawnError;
    if (r.timedOut) return "the checker came to no end in " + std::to_string(timeoutMs / 1000) + " s";
    if (r.exitCode == 0) return {};
    return r.stdoutText.empty() ? "the checker ended with " + std::to_string(r.exitCode) : r.stdoutText;
}

}  // namespace

LoweredProgram lowerProved(const std::string& checker, const std::string& path, const modules::ModuleOptions& options, SourceSet& sources,
                           DiagnosticSink& diags, bool& simple) {
    const Folder folder;
    const std::string written = folder.file("program.txt"), lowered = folder.file("lowered.txt");
    const auto refuse = [&](const std::string& why) {
        diags.error(Span{}, "not proved: " + why);
        return LoweredProgram{};
    };

    simple = false;
    LoweredProgram program = lowerChecked(path, options, sources, diags, std::nullopt);
    if (!program.il) return program;
    if (!write(written, check::exportFunctions(*program.source, *program.il))) return refuse("cannot write '" + written + "'");
    if (failed({checker, written, "--whole"}, kFirstMs).empty()) return program;

    if (const std::string why = failed({checker, written, "--write", lowered}, kSecondMs); !why.empty()) return refuse(why);
    const std::optional<std::string> text = contentsOf(lowered);
    const auto programs = text ? check::importedPrograms(*text) : std::vector<std::string_view>{};
    if (programs.size() != 1) return refuse("cannot read '" + lowered + "'");
    simple = true;
    // Into the module that is there: to load the program again would number its classes otherwise.
    takeLowered(program, std::string(programs[0]), diags);
    if (!program.il) return program;
    if (!write(written, check::exportFunctions(*program.source, *program.il))) return refuse("cannot write '" + written + "'");
    if (const std::string why = failed({checker, written, "--compiled", "--whole"}, kSecondMs); !why.empty()) return refuse(why);
    return program;
}

}  // namespace bronze::cli
