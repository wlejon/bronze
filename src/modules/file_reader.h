#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "lex/token.h"
#include "modules/commonjs.h"
#include "modules/modules.h"
#include "modules/node_resolve.h"
#include "modules/project_config.h"
#include "parse/source_options.h"
#include "support/diagnostics.h"
#include "support/source.h"

// How each file of a graph is read: the options its project configuration, the
// host's settings and its own pragma comments give it, and whether it is an ES
// module or a CommonJS one. The loader (graph.cpp) walks the graph; this
// answers for one file at a time.
namespace bronze::modules {

// What led to a file.
enum class Arrival : uint8_t {
    Entry,
    Import,
    Require,
    // Text no file holds, or a host made: an ES module, whatever is in it.
    Generated,
};

struct FileReading {
    SourceOptions source;
    bool commonJs = false;
    bool foldsNodeEnv = false;
    // The file's tokens, for the first parse to take.
    std::vector<Token> tokens;
    bool hasTokens = false;
};

class FileReader {
public:
    explicit FileReader(const ModuleOptions& options)
        : options_(options), configs_(options.settings.tsconfigPath) {}

    // The configuration governing `file`, null when there is none; false, with
    // the error reported at `span`, for one that cannot be read. Records the
    // file's directory in the dependency log.
    bool configure(const std::filesystem::path& file, Span span, DiagnosticSink& diags,
                   const ProjectConfig*& config);

    // A specifier written in `importer`, ready to resolve.
    Request request(const std::string& specifier, const std::filesystem::path& importer,
                    RequestKind kind, const ProjectConfig* config) const;

    // Decides how the file is read, lexing it to do so. `governedBy` is the
    // path whose configuration applies: the file's own, or where an entry says
    // it lives. A text that does not lex is left for `lex` to report.
    bool read(const SourceBuffer& buffer, const std::filesystem::path& path,
              const std::filesystem::path& governedBy, Arrival arrival, Span span,
              DiagnosticSink& diags, FileReading& out);

    // The tokens of a file read so, folded where its reading says.
    std::vector<Token> lex(const SourceBuffer& buffer, const FileReading& reading,
                           DiagnosticSink& diags) const;

private:
    bool isCommonJs(const std::vector<Token>& tokens, const std::filesystem::path& path,
                    Arrival arrival) const;

    const ModuleOptions& options_;
    ProjectConfigs configs_;
    std::set<std::string> contexts_;  // the directories already in the log
};

// What `with { type: … }` makes of a file. False for a type that is none.
bool dataKindOfType(std::string_view type, DataKind& kind);

// The body of a data module. False, reported at `span`, for a JSON file that
// does not parse.
bool dataModuleBody(DataKind kind, const std::string& path, std::string_view text, Span span,
                    DiagnosticSink& diags, std::string& source);

}  // namespace bronze::modules
