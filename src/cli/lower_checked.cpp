#include "cli/lower_checked.h"

#include "check/js_import.h"
#include "il/verifier.h"
#include "lower/lower.h"
#include "types/infer.h"

#include <fstream>
#include <sstream>

namespace bronze::cli {

LoweredProgram lowerChecked(const std::string& path, const modules::ModuleOptions& options, SourceSet& sources, DiagnosticSink& diags,
                            const std::optional<std::string>& simple, const std::vector<std::string>& hostGlobals) {
    const std::vector<std::string>* const names = hostGlobals.empty() ? nullptr : &hostGlobals;
    LoweredProgram out;
    out.source = modules::loadProgram(path, sources, diags, options);
    if (!out.source) return out;
    const auto inferred = types::inferModule(*out.source, diags, names);
    if (diags.hasErrors() || !inferred) return out;
    auto lowered = lower::lowerModule(*out.source, diags, &*inferred, names, &sources);
    if (diags.hasErrors() || !lowered) return out;
    out.il = std::move(lowered);
    if (simple) takeLowered(out, *simple, diags);
    return out;
}

void takeLowered(LoweredProgram& program, const std::string& simple, DiagnosticSink& diags) {
    if (const std::string why = check::importFunctions(simple, *program.il); !why.empty()) {
        diags.error(Span{}, why);
        program.il.reset();
    } else if (!il::verify(*program.il, diags, 1)) {
        program.il.reset();
    }
}

std::optional<std::string> contentsOf(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return in ? std::optional(text.str()) : std::nullopt;
}

}  // namespace bronze::cli
