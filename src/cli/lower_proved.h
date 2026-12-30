#pragma once

// `bronze build --proved <checker>`: a program whose every function the checker
// proved in Lean (formal/) has accepted. What bronze lowered is given to it
// first, and if there is a function that it does not accept, what formal/ lowers
// from the source is, for the whole program: the two lay out scopes differently.
// The module that comes back is the one that was written out for the checker.

#include "cli/lower_checked.h"

namespace bronze::cli {

// `checker` is the path of formal/'s `check`. If neither is accepted there is
// no module, and `diags` has what the checker said. `simple` is whether it is
// the second.
LoweredProgram lowerProved(const std::string& checker, const std::string& path, const modules::ModuleOptions& options, SourceSet& sources,
                           DiagnosticSink& diags, bool& simple);

}  // namespace bronze::cli
