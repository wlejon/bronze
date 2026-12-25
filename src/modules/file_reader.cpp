// How one file of a graph is read (file_reader.h).

#include "modules/file_reader.h"

#include "json/json.h"
#include "lex/lexer.h"
#include "modules/json_file.h"
#include "modules/resolve.h"
#include "parse/parser.h"

namespace bronze::modules {

bool FileReader::configure(const std::filesystem::path& file, Span span, DiagnosticSink& diags,
                           const ProjectConfig*& config) {
    std::string error;
    config = configs_.forFile(file, error);
    if (!error.empty()) {
        diags.error(span, "the project configuration of " + file.string() + ": " + error);
        return false;
    }
    if (options_.dependencyLog && file.has_parent_path() &&
        contexts_.insert(file.parent_path().generic_string()).second) {
        options_.dependencyLog->contexts.push_back(
            {file.generic_string(), config ? config->file.generic_string() : std::string(),
             contextFingerprint(file, config)});
    }
    return true;
}

Request FileReader::request(const std::string& specifier, const std::filesystem::path& importer,
                            RequestKind kind, const ProjectConfig* config) const {
    Request out;
    out.specifier = specifier;
    out.importer = importer;
    out.kind = kind;
    out.development = options_.settings.development;
    out.conditions = options_.settings.conditions;
    out.config = config;
    out.extraExtensions = options_.extraExtensions;
    return out;
}

// Node's rule: the extension, then the package's `type`, then what the text
// is. Two questions are asked before `type`: import and export declarations
// make an ES module of any file, since bundlers' packages leave `type` out,
// and a program's own entry is a script unless something says otherwise.
bool FileReader::isCommonJs(const std::vector<Token>& tokens, const std::filesystem::path& path,
                            Arrival arrival) const {
    const std::string ext = path.extension().generic_string();
    if (ext == ".cjs" || ext == ".cts") return true;
    if (ext == ".mjs" || ext == ".mts" || arrival == Arrival::Generated) return false;
    if (arrival == Arrival::Entry && !options_.settings.commonJsEntry) return false;
    if (hasModuleSyntax(tokens)) return false;
    const std::string type = packageType(path);
    if (type == "module") return false;
    if (arrival == Arrival::Require || (arrival == Arrival::Import && type == "commonjs")) return true;
    return usesCommonJs(tokens, isInNodeModules(path));
}

bool FileReader::read(const SourceBuffer& buffer, const std::filesystem::path& path,
                      const std::filesystem::path& governedBy, Arrival arrival, Span span,
                      DiagnosticSink& diags, FileReading& out) {
    if (arrival == Arrival::Generated) return true;

    const ProjectConfig* config = nullptr;
    if (!configure(governedBy, span, diags, config)) return false;
    if (config) out.source = config->source;
    const CompileSettings& settings = options_.settings;
    JsxOptions& jsx = out.source.jsx;
    if (settings.classicJsx) jsx.classic = *settings.classicJsx;
    if (settings.development) jsx.development = true;
    if (!settings.jsxImportSource.empty()) jsx.importSource = settings.jsxImportSource;
    if (!settings.jsxFactory.empty()) jsx.factory = settings.jsxFactory;
    if (!settings.jsxFragmentFactory.empty()) jsx.fragmentFactory = settings.jsxFragmentFactory;
    const bool isJsx = isJsxPath(buffer.name());
    if (isJsx) applyJsxPragmas(buffer.text(), jsx);

    DiagnosticSink scratch;
    out.tokens = lex(buffer, out, scratch);
    if (scratch.size() != 0) {
        out.tokens.clear();
        const std::string ext = path.extension().generic_string();
        out.commonJs = ext == ".cjs" || ext == ".cts";
        return true;
    }
    out.commonJs = (Parser::isTypeScriptPath(buffer.name()) && rewriteTypeScriptCommonJs(out.tokens)) ||
                   isCommonJs(out.tokens, path, arrival);
    out.foldsNodeEnv = out.commonJs || isJsx || isInNodeModules(path);
    if (out.foldsNodeEnv) foldNodeEnv(out.tokens, settings.development);
    out.hasTokens = true;
    return true;
}

std::vector<Token> FileReader::lex(const SourceBuffer& buffer, const FileReading& reading,
                                   DiagnosticSink& diags) const {
    Lexer lexer(buffer, diags);
    lexer.setJsx(isJsxPath(buffer.name()), Parser::isTypeScriptPath(buffer.name()));
    lexer.setHtmlComments(buffer.fileId() == 0 && (options_.classicScript || options_.evalCode));
    std::vector<Token> tokens = lexer.lex();
    if (reading.foldsNodeEnv && !diags.hasErrors()) foldNodeEnv(tokens, options_.settings.development);
    return tokens;
}

bool dataKindOfType(std::string_view type, DataKind& kind) {
    if (type == "json") kind = DataKind::Json;
    else if (type == "text") kind = DataKind::Text;
    else if (type == "bytes") kind = DataKind::Bytes;
    else return false;
    return true;
}

bool dataModuleBody(DataKind kind, const std::string& path, std::string_view text, Span span,
                    DiagnosticSink& diags, std::string& source) {
    if (kind == DataKind::Json) {
        std::string_view body = text;
        if (body.substr(0, 3) == "\xEF\xBB\xBF") body.remove_prefix(3);
        std::string error;
        if (!json::parse(jsonUnits(body), error)) {
            diags.error(span, path + " is not valid JSON: " + error);
            return false;
        }
    }
    source = dataModuleSource(kind, text);
    return true;
}

}  // namespace bronze::modules
