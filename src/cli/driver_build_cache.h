#pragma once

#include <optional>
#include <string>
#include <vector>

#include "il/il.h"
#include "lower/native_manifest.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "support/timings.h"

namespace bronze::cli {

struct AotIlCacheInputs {
    std::string sourcePath;
    modules::ModuleOptions moduleOptions;
    std::vector<std::string> hostGlobals;
    std::string nativeManifestPath;
    std::string nativeLibPath;
};

// Loads a cached lowered AOT il::Module, or parses, infers, lowers, and caches it.
std::optional<il::Module> loadOrLowerAotIl(const AotIlCacheInputs& in,
                                           const lower::NativeManifest* nativeManifest,
                                           SourceSet& sources, DiagnosticSink& diags,
                                           support::PhaseTimer& timer);

}  // namespace bronze::cli
