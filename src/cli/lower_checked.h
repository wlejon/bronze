#pragma once

// A program lowered as `bronze check-source` compares it and writes it out for
// formal/. `bronze build --lowered` compiles this same module, so that what was
// checked is what is built: without the library of self-hosted built-ins that
// other builds compile in, whose calls are not of the source's.

#include "ast/ast.h"
#include "il/il.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace bronze::cli {

struct LoweredProgram {
    std::unique_ptr<ast::Module> source;
    std::optional<il::Module> il;  // none: `diags` has the reason
};

// `simple`: what formal/ lowered the program's functions to (js_import.h),
// that they are to be instead; the IL verifier has passed the outcome.
// `hostGlobals`: the names an embedding host provides.
LoweredProgram lowerChecked(const std::string& path, const modules::ModuleOptions& options, SourceSet& sources, DiagnosticSink& diags,
                            const std::optional<std::string>& simple, const std::vector<std::string>& hostGlobals = {});

// The same of a program that is lowered already: afterwards it has the
// functions of `simple`, or no module.
void takeLowered(LoweredProgram& program, const std::string& simple, DiagnosticSink& diags);

std::optional<std::string> contentsOf(const std::string& path);

}  // namespace bronze::cli
