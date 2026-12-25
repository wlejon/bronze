#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "modules/project_config.h"
#include "support/diagnostics.h"
#include "support/source.h"

// Node's module resolution (its ESM and CommonJS algorithms, which share the
// package half): `node_modules`, a package.json's `exports` and `imports` maps
// with conditions, patterns and fallback arrays, self references, and the
// legacy `main`; and the two fields bundlers added, `browser` and `module`.
namespace bronze::modules {

enum class RequestKind : uint8_t { Import, Require };

// One specifier to resolve, with everything the answer depends on beyond the
// file system.
struct Request {
    std::string specifier;
    std::filesystem::path importer;
    RequestKind kind = RequestKind::Import;
    // `development` in place of `production` among the conditions.
    bool development = false;
    // The host's own conditions, tried beside the standard ones.
    std::vector<std::string> conditions;
    // The project configuration governing the importer, or null.
    const ProjectConfig* config = nullptr;
    std::vector<std::string> extraExtensions;
    // An import attribute says how the file is read, so its extension does
    // not have to.
    bool anyFile = false;
};

// A resolved path, or why there is none. `code` is the `code` property node
// gives the error a program would catch.
struct Resolution {
    std::filesystem::path path;
    std::string error;
    std::string code;
    bool ok() const { return error.empty(); }
};

// A bare specifier, or a `#name` of the package's own imports map.
Resolution resolvePackage(const Request& request);

// The TypeScript file a `.js`, `.jsx`, `.mjs` or `.cjs` specifier stands for
// when no such file exists: `./a.js` names `a.ts` or `a.tsx`.
bool sourceForOutput(std::filesystem::path& path);

// `path` as require() completes it: itself, with an extension, or as a
// directory with a package.json `main` or an index file.
bool completePath(std::filesystem::path& path, const std::vector<std::string>& extraExtensions);

// Whether require() semantics, the project's configuration, or an importer
// written for bundlers (`isBundledPackage`) let this request leave an
// extension or an index file unsaid.
bool completes(const Request& request);

// Whether `file` is in an installed package with a `module` entry. That field
// is one bundlers read and node does not, so its files are written to their
// rules.
bool isBundledPackage(const std::filesystem::path& file);

// The path of the module a `browser` map's `false` stands for: an empty
// object. No file system holds it.
inline constexpr const char* kEmptyModulePath = "(empty module)";
bool isEmptyModule(const std::filesystem::path& path);

// An npm package that is a native addon's JavaScript half, and whose API a host
// has under the same name: an installed copy could only fail to load its
// addon, so the host's `require` is asked in its place.
bool isHostPackage(std::string_view specifier);
// The path of the module an import of one stands for, and the name back from
// it ("" for any other path). No file system holds it.
std::filesystem::path hostModulePath(std::string_view name);
std::string hostModuleName(const std::filesystem::path& path);

// The `browser` map of the package `path` is in, applied to it.
void replaceFileForBrowser(std::filesystem::path& path);

// The `browser` map of the importer's package, applied to a bare specifier:
// another package's name in `specifier`, or a file in `path`.
enum class BrowserPackage : uint8_t { Same, Renamed, File };
BrowserPackage replacePackageForBrowser(const Request& request, std::string& specifier,
                                        std::filesystem::path& path);

// The configuration's `paths` and `baseUrl` applied to a specifier that is
// not relative. False when neither leads to a file.
bool resolveConfiguredPath(const Request& request, std::filesystem::path& out);

// "fs" of `node:fs` or of a bare `fs`, `fs/promises`; empty for anything that
// is not one of node's built-in modules.
std::string_view nodeBuiltinName(std::string_view specifier);

// The nearest package.json at or above `file`, stopping at a node_modules
// directory. False when there is none.
bool packageScope(const std::filesystem::path& file, std::filesystem::path& manifest);

// "module", "commonjs", or "" for the `type` of the package `file` is in.
std::string packageType(const std::filesystem::path& file);

}  // namespace bronze::modules
