#pragma once

#include <optional>
#include <string>
#include <vector>

#include "ast/ast.h"
#include "il/il.h"
#include "support/diagnostics.h"
#include "types/result.h"

namespace bronze::lower {

// The AST -> IL pass. `inference` is the side table inference produces.
// `hostGlobals` is the `--host-globals` manifest, already read and validated
// by the CLI: identifiers an EMBEDDING HOST promises to register with the
// runtime before the program runs. Each joins the provided-globals set, so a
// read lowers to the same `global.get` a builtin does instead of the
// unresolved-name warning and runtime ReferenceError. Nullable like `inference`.
class NativeManifest;
struct SelfHostLibrary;

std::optional<il::Module> lowerModule(const ast::Module& astModule, DiagnosticSink& diags,
                                      const types::InferenceResult* inference = nullptr,
                                      const std::vector<std::string>* hostGlobals = nullptr,
                                      const SourceSet* sources = nullptr,
                                      const NativeManifest* nativeManifest = nullptr,
                                      bool selfHost = false,
                                      const SelfHostLibrary* selfHostLibrary = nullptr,
                                      bool splitFastEntries = false,
                                      // Take the ways in that need no entry
                                      // (builtin_calls.cpp); the fast entries do too.
                                      bool splitBuiltins = false);

// THE SELF-HOSTED LIBRARY AS PROGRAM CODE (selfhost_merge.cpp). The
// self-hosted builtins (src/selfhost) are a prebuilt object every runtime
// links; an ahead-of-time program ALSO compiles the ones it can reach as its
// own functions, so that a site such as `arr.map(f)` calls the builtin's body
// as one of the program's. This is the library lowered for that: the
// self-host dialect's IL before the end of lowering, which the program's own
// lowering then finishes with it.
//
// One implementation: the prebuilt object and this IL are the same text
// through the same lowering (src/selfhost/selfhost_library.h owns the text).
// A program's copy is reached only behind `is.plain_array` (il_op.h), which
// holds only for a receiver whose [[Get]] of the method's key answers the
// intrinsic function (Array.prototype refuses every change, rt_prop_write.cpp,
// and an Array at the bare array shape has nothing that could shadow it).
// So the copy runs exactly where a call would have entered the prebuilt
// function with the same arguments, and it IS that function's algorithm.
struct SelfHostLibrary {
    il::Module module;
    struct Builtin {
        // The method's property key ("map") and the registry key
        // ("Array.prototype.map").
        std::string method;
        std::string key;
        // The registered function, and the function a call site enters: the
        // same one, or the row's DIRECT ENTRY (builtins.js `reduceCounted`),
        // which takes (receiver, the declared parameters, the argument
        // count) where the registered one has a rest parameter.
        uint32_t function = 0;
        uint32_t direct = 0;
        bool counted = false;
    };
    std::vector<Builtin> builtins;
    // The library's text and its name, which the program carries as one more
    // source file (its instructions' spans name it).
    std::string sourceName;
    std::string sourceText;
};
std::optional<SelfHostLibrary> lowerSelfHostLibrary(const ast::Module& astModule, DiagnosticSink& diags,
                                                    const types::InferenceResult* inference,
                                                    const SourceSet* sources);

// THE AHEAD-OF-TIME FRONT END, for every compile whose output is kept:
// `bronze build` and the evaluator's module builds (eval::buildModule, what a
// host compiles an installed app's scripts with). What such a compile always
// does is decided here and nowhere else: the two callers fill in what they
// have and cannot differ in what runs. The JIT calls lowerModule.
struct AheadOfTimeOptions {
    // The host's global names, or null for a program with no host.
    const std::vector<std::string>* hostGlobals = nullptr;
    const NativeManifest* nativeManifest = nullptr;
    // The self-hosted builtins' compile (src/selfhost; lower_selfhost.cpp):
    // `$Name(...)` intrinsics, no global reads, `$Builtin` registrations.
    bool selfHost = false;
    // The library a program compiles in (SelfHostLibrary above):
    // src/selfhost/selfhost_library.h `selfhost::library()`, which every
    // caller passes. Null only for the library's own compile.
    const SelfHostLibrary* selfHostLibrary = nullptr;
};
std::optional<il::Module> lowerAheadOfTime(const ast::Module& astModule, DiagnosticSink& diags,
                                           const types::InferenceResult* inference, const SourceSet* sources,
                                           const AheadOfTimeOptions& options);

// The kind a TypeScript annotation claims, as the lattice states it: `number`,
// an array type, a class's instances (an object), an alias followed to what
// it names. `Dynamic` when the annotation claims no one kind — a union of
// two, an interface, or a name no declaration answers. It types nothing.
types::Type annotationHint(const ast::TypeNode& type);

}  // namespace bronze::lower
