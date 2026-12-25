#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "parse/source_options.h"

// tsconfig.json and jsconfig.json: the parts of them that change what a file
// compiles to or which file a specifier names. Checking options, `files` and
// `include` say nothing here; a program is what its entry reaches.
namespace bronze::modules {

struct ProjectConfig {
    std::filesystem::path file;
    // Every configuration read, `extends` bases included, nearest last.
    std::vector<std::string> filesRead;

    SourceOptions source;

    // `paths`: a pattern with at most one `*`, and its targets as absolute
    // paths, in the order written.
    std::vector<std::pair<std::string, std::vector<std::filesystem::path>>> paths;
    std::filesystem::path baseUrl;  // absolute; empty when not set
    // The configuration's moduleResolution completes `./x` to `./x.ts` or
    // `./x/index.ts`: every mode but node16 and nodenext.
    bool completesPaths = true;
    // `resolveJsonModule`: a .json import needs no `with { type: "json" }`.
    bool resolveJson = false;
};

// The configurations of one load, each read once.
class ProjectConfigs {
public:
    // `explicitFile` names the one configuration every file outside
    // node_modules uses (`--tsconfig`); empty looks beside each file and then
    // upward, a tsconfig.json before a jsconfig.json.
    explicit ProjectConfigs(std::filesystem::path explicitFile = {})
        : explicit_(std::move(explicitFile)) {}

    // The configuration governing `file`, or null when none does. A
    // configuration that cannot be read fills `error` and is null.
    const ProjectConfig* forFile(const std::filesystem::path& file, std::string& error);

    // The files read so far, in a stable order.
    std::vector<std::string> filesRead() const;

private:
    struct Entry {
        std::unique_ptr<ProjectConfig> config;
        std::string error;
    };
    const Entry& load(const std::filesystem::path& file);

    std::filesystem::path explicit_;
    std::map<std::string, Entry> byFile_;
    std::map<std::string, std::string> fileForDir_;  // "" when no config governs it
};

// Whether `path` is inside a node_modules directory, whose files are published
// code that the project's own configuration does not describe.
bool isInNodeModules(const std::filesystem::path& path);

}  // namespace bronze::modules
