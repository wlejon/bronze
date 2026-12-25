#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "modules/modules.h"
#include "modules/node_resolve.h"
#include "support/diagnostics.h"
#include "support/source.h"

// Specifier resolution as the rest of this module calls it. `resolve.cpp`
// decides what KIND of specifier it is holding; `node_resolve.cpp` knows what a
// `node_modules` directory and a `package.json` mean. Not part of `modules.h`:
// nothing outside this module resolves a specifier itself.
namespace bronze::modules {

// The one file rule every resolved path obeys, wherever the path came from: it
// must name an existing REGULAR FILE that bronze reads. An import's path is
// taken exactly as written: bronze appends no extension to it and looks for no
// directory index, because both are a way to pick a file the program did not
// name. A `require`, and an import under a tsconfig.json whose moduleResolution
// does so, are completed before they get here (`completes`).
//
// So that the refusal is still useful, the paths a guesser WOULD have reached
// are looked at and named, without being taken: one of them is a "you meant
// this, write it" and two or more is the ambiguity itself, spelled out rather
// than silently broken by a precedence rule.
//
// `what` names the thing being resolved, for the message ("module specifier
// \"./x\"", "\"main\" of package \"lib\"").
bool requireExistingFile(const std::filesystem::path& path, const std::string& what, Span span,
                         DiagnosticSink& diags, const std::vector<std::string>& extraExtensions = {},
                         bool anyFile = false);

// Whether a file NAME is one bronze reads as a module of code: `.js`, `.mjs`,
// `.cjs`, `.jsx`, the TypeScript spellings `.ts`, `.mts`, `.cts` and `.tsx`,
// `.wasm`, or any host-registered `extraExtensions`. A `.json` file is not one:
// what it is depends on how it was asked for.
bool isModuleFileName(const std::string& name, const std::vector<std::string>& extraExtensions = {});

// The whole of specifier resolution (modules.h's `resolveSpecifier` is this
// for an import nothing configures): the module roots and the import map, a
// relative path, the project configuration's `paths`, and a package.
bool resolveSpecifier(const Request& request, const std::vector<ModuleRoot>& moduleRoots,
                      Span span, DiagnosticSink& diags, std::filesystem::path& out);

// What `DependencyLog::Context::fingerprint` holds for a file `config` governs.
std::string contextFingerprint(const std::filesystem::path& file, const ProjectConfig* config);

// The regular files in `dir` whose names start with `namePrefix` and end with
// `tail` (strictly longer than both together), sorted: what a template-literal
// glob matches. Shared by the loader and by `dependenciesUnchanged`, which must
// list a directory exactly as the load did.
std::vector<std::string> listGlobMatches(const std::filesystem::path& dir, const std::string& namePrefix,
                                         const std::string& tail);

}  // namespace bronze::modules
