// The self-hosted builtins' build (src/selfhost/README.md): the library's
// source compiled ahead of time, as the object every runtime image links.
//
// The pipeline is `bronze build --emit-obj`'s, with the self-host dialect on
// (lower_selfhost.cpp), the entry named `bronze_selfhost_main` (the runtime
// enters it once per thread, runtime/selfhost.cpp), no function source kept
// (a builtin's toString is the NativeFunction form), and direct calls, which
// an image build has: the library is linked into the runtime and is machine
// code for the life of the process.

#include "selfhost/selfhost_build.h"
#include "selfhost/selfhost_library.h"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "codegen-brass/brass_backend.h"
#include "lower/lower.h"
#include "modules/modules.h"
#include "support/diagnostics.h"
#include "support/source.h"
#include "types/infer.h"

namespace bronze::selfhost {

namespace {

int build(const std::string& outputPath, const std::string& entry, std::string text, const std::string& name) {
    SourceSet sources;
    DiagnosticSink diags;
    modules::ModuleOptions moduleOptions{{}, {}};
    auto astModule = modules::loadProgramSource(std::move(text), name,
                                                sources, diags, moduleOptions);
    const auto fail = [&]() {
        std::fputs(diags.render(sources).c_str(), stderr);
        return 1;
    };
    if (!astModule) return fail();
    auto inferred = types::inferModule(*astModule, diags);
    if (diags.hasErrors() || !inferred) return fail();

    lower::AheadOfTimeOptions aot;
    aot.selfHost = true;
    auto ilModule = lower::lowerAheadOfTime(*astModule, diags, &*inferred, &sources, aot);
    if (diags.hasErrors() || !ilModule) return fail();
    ilModule->sourceTexts.clear();

    BrassBackend backend;
    backend.setEntrySymbol(entry);
    backend.setDirectJsCalls(true);
    if (!backend.emitObject(*ilModule, outputPath, diags)) return fail();
    return 0;
}

}  // namespace

int runSelfHostBuild(const std::string& outputPath) {
    // The text the compiler carries (selfhost_library.h), which is also what
    // a program compiles in: one source, one meaning.
    return build(outputPath, "bronze_selfhost_main", std::string(librarySource()), "bronze:selfhost/builtins.js");
}

int runSelfHostBuild(const std::string& outputPath, const std::string& entry, const std::vector<std::string>& sources) {
    std::string text;
    for (const std::string& path : sources) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "bronze_stage0: cannot read %s\n", path.c_str());
            return 1;
        }
        text.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    return build(outputPath, entry, std::move(text), "bronze:selfhost/" + entry + ".js");
}

}  // namespace bronze::selfhost
