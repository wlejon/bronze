// Resolution asked for by a running program rather than by a load.

#include "modules/modules.h"
#include "modules/project_config.h"
#include "modules/resolve.h"

namespace bronze::modules {

std::string resolveForProgram(const std::string& specifier, const std::filesystem::path& importer,
                              const std::vector<ModuleRoot>& moduleRoots,
                              const std::vector<std::string>& extraExtensions,
                              const CompileSettings& settings, std::string& error, bool* names) {
    if (names) *names = false;
    ProjectConfigs configs(settings.tsconfigPath);
    Request request;
    request.specifier = specifier;
    request.importer = importer;
    request.development = settings.development;
    request.conditions = settings.conditions;
    request.extraExtensions = extraExtensions;
    // What the file is read as is not asked: any existing file has a URL.
    request.anyFile = true;
    request.config = configs.forFile(importer, error);
    if (!error.empty()) return {};
    DiagnosticSink diags;
    std::filesystem::path path;
    if (!resolveSpecifier(request, moduleRoots, Span{}, diags, path)) {
        error = diags.all().empty() ? "it names no file" : diags.all().front().message;
        return {};
    }
    if (names) *names = true;
    if (const std::string host = hostModuleName(path); !host.empty()) {
        error = "\"" + host + "\" is the host's, and has no file";
        return {};
    }
    if (isEmptyModule(path)) {
        error = "the package's \"browser\" map leaves it out";
        return {};
    }
    return path.generic_string();
}

}  // namespace bronze::modules
