// A module specifier to a file on disk: which KIND of specifier this is, and
// the one file rule all of them share.
//
// There are three kinds and bronze answers each differently. A RELATIVE
// specifier is joined to the importing file's directory, which is the whole
// algorithm. A BARE specifier or a `#name` is a package's, and node_resolve.cpp
// reads `node_modules` and the package.json files for it, after the project
// configuration's `paths`. Everything else — an absolute path in an import, a
// URL, a `node:` builtin — is a named error, because bronze has no answer for
// it and a guess would be a different program.
//
// An import does not GUESS: no extension is appended and no directory index is
// looked for. Each of those is a place to pick a different file than the one
// the program meant, and picking wrong there is not a compile error — it is a
// different program. Where the program itself says it means the guess (a
// `require`, a tsconfig.json's moduleResolution), the order is node's.

#include <string>
#include <string_view>
#include <vector>

#include "modules/modules.h"
#include "modules/node_resolve.h"
#include "modules/page_path.h"
#include "modules/resolve.h"

namespace bronze::modules {

namespace {

bool isRelative(const std::string& s) {
    return s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0 || s == "." || s == "..";
}

bool isAbsolute(const std::string& s) {
    if (s[0] == '/' || s[0] == '\\') return true;
    return s.size() >= 3 && s[1] == ':' && (s[2] == '/' || s[2] == '\\');  // a Windows drive letter
}

// A specifier bronze will not read as a package name, each for its own reason.
// Answering with the empty string means "this is an ordinary bare specifier".
const char* unsupportedSpecifierKind(const std::string& s) {
    if (isAbsolute(s)) return "an absolute path";
    if (s[0] == '#') return nullptr;  // a key of an imports map, whatever it holds
    if (s.find("://") != std::string::npos) return "a URL";
    // A scheme with no `//` after it: `data:text/javascript,...`.
    const size_t colon = s.find(':');
    if (colon != std::string::npos && colon > 0 && s.find('/') > colon) {
        return "a URL scheme (bronze has no `data:` evaluator)";
    }
    return nullptr;
}

std::string builtinMessage(const std::string& specifier, std::string_view name) {
    return "\"" + specifier + "\" is node's built-in module \"" + std::string(name) +
           "\", which bronze does not have; an import map entry or a module root for \"" + specifier +
           "\" can name a file that stands for it";
}

// `path` as the request may complete it. An import that a tsconfig.json lets
// leave the extension off names a source before the output built beside it, as
// TypeScript reads it.
void complete(const Request& request, std::filesystem::path& path) {
    if (sourceForOutput(path) || !completes(request)) return;
    if (request.kind == RequestKind::Import && request.config) {
        std::error_code ec;
        for (const char* ext : {".ts", ".tsx"}) {
            const std::filesystem::path source = std::filesystem::path(path).concat(ext);
            if (!std::filesystem::is_regular_file(source, ec)) continue;
            path = source;
            return;
        }
    }
    completePath(path, request.extraExtensions);
}

// The paths a resolver that DID guess would have reached. Ordered, and the
// order is the message's: a fixed list, never a directory listing, so two runs
// on one tree say the same thing.
std::vector<std::filesystem::path> nearMisses(const std::filesystem::path& path) {
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    const std::filesystem::path candidates[] = {
        std::filesystem::path(path).concat(".js"),
        std::filesystem::path(path).concat(".mjs"),
        std::filesystem::path(path).concat(".ts"),
        std::filesystem::path(path).concat(".jsx"),
        std::filesystem::path(path).concat(".tsx"),
        path / "index.js",
        path / "index.mjs",
    };
    for (const auto& candidate : candidates) {
        if (std::filesystem::is_regular_file(candidate, ec)) found.push_back(candidate);
    }
    return found;
}

}  // namespace

bool isModuleFileName(const std::string& name, const std::vector<std::string>& extraExtensions) {
    static const char* const kExtensions[] = {".js",  ".mjs", ".cjs", ".jsx", ".ts",
                                              ".mts", ".cts", ".tsx", ".wasm"};
    for (const char* ext : kExtensions) {
        const size_t n = std::char_traits<char>::length(ext);
        // `>=`, not `>`: a glob tail is often the bare extension.
        if (name.size() >= n && name.compare(name.size() - n, n, ext) == 0) return true;
    }
    for (const std::string& ext : extraExtensions) {
        if (!ext.empty() && name.size() >= ext.size() &&
            name.compare(name.size() - ext.size(), ext.size(), ext) == 0) {
            return true;
        }
    }
    return false;
}

bool requireExistingFile(const std::filesystem::path& path, const std::string& what, Span span,
                         DiagnosticSink& diags, const std::vector<std::string>& extraExtensions,
                         bool anyFile) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
        if (anyFile || path.extension() == ".json" ||
            isModuleFileName(path.filename().generic_string(), extraExtensions)) {
            return true;
        }
        if (path.extension() == ".node") {
            diags.error(span, "cannot resolve " + what + ": " + path.string() +
                                  " is a native addon built for node, whose ABI bronze does not have");
            return false;
        }
        // A real file that is not a module. Refused HERE, at the import that
        // named it, because the alternative is to lex it — and a parse error
        // inside a `.gitignore` names the wrong file entirely.
        diags.error(span, "cannot resolve " + what + ": " + path.string() +
                              " is not a JavaScript module (bronze reads .js, .mjs, .cjs, .jsx, .ts, "
                              ".mts, .cts, .tsx, .json and .wasm files, and any file imported "
                              "with { type: \"text\" } or { type: \"bytes\" })");
        return false;
    }

    std::string message = "cannot resolve " + what + ": " + path.string() + " is no file";
    const std::vector<std::filesystem::path> misses = nearMisses(path);
    if (misses.empty()) {
        message += " (bronze does not guess an extension or a directory index)";
    } else if (misses.size() == 1) {
        message += ", and bronze does not guess an extension or a directory index — name " +
                   misses[0].string() + " exactly";
    } else {
        // The ambiguity itself. A precedence rule would pick one of these and
        // compile a program that is not the one on disk, which is the failure
        // this whole file exists to refuse.
        message += ", and it is ambiguous which file was meant:";
        for (size_t i = 0; i < misses.size(); ++i) {
            message += (i ? ", " : " ") + misses[i].string();
        }
        message += " all exist; bronze picks none of them — name one exactly";
    }
    diags.error(span, message);
    return false;
}

namespace {

// The longest module root whose prefix the specifier starts with, on a path
// boundary — or null when none does. Longest wins so that `three/addons/` beats
// `three` for a specifier both could claim.
const ModuleRoot* longestMatchingRoot(const std::string& specifier,
                                      const std::vector<ModuleRoot>& moduleRoots) {
    const ModuleRoot* bestRoot = nullptr;
    for (const auto& root : moduleRoots) {
        if (root.prefix.empty()) continue;
        bool matches = false;
        if (specifier == root.prefix) {
            matches = true;
        } else if (specifier.rfind(root.prefix, 0) == 0) {
            const char after = specifier[root.prefix.size()];
            const char last = root.prefix.back();
            if (last == '/' || last == '\\' || after == '/' || after == '\\') matches = true;
        }
        if (matches && (!bestRoot || root.prefix.size() > bestRoot->prefix.size())) {
            bestRoot = &root;
        }
    }
    return bestRoot;
}

// What a matched root contributes: the specifier's tail joined onto the root's
// target, canonicalized where it can be.
std::filesystem::path underRoot(const ModuleRoot& root, const std::string& specifier) {
    std::string sub = specifier.substr(root.prefix.size());
    while (!sub.empty() && (sub[0] == '/' || sub[0] == '\\')) sub.erase(0, 1);
    std::error_code ec;
    const std::filesystem::path candidate = sub.empty() ? root.target : (root.target / sub);
    const std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
    return ec ? candidate : resolved;
}

}  // namespace

// The DIRECTORY a specifier prefix names. Used only by the template-literal
// glob, which has a head like `./Sidebar.Geometry.` and needs the folder it
// sits in before it can know what the interpolation could be.
//
// Quiet by design — no span, no sink. "That head names no directory" is the
// same answer as "the glob matched nothing", and neither is a compile error:
// the program may never take that path, and a browser would not look until it
// did.
bool resolveSpecifierDirectory(const std::string& dirSpecifier,
                               const std::filesystem::path& importerPath,
                               const std::vector<ModuleRoot>& moduleRoots,
                               std::filesystem::path& out) {
    if (dirSpecifier.empty()) return false;
    if (const ModuleRoot* root = longestMatchingRoot(dirSpecifier, moduleRoots)) {
        out = underRoot(*root, dirSpecifier);
    } else if (isRelative(dirSpecifier)) {
        std::error_code ec;
        const std::filesystem::path candidate = importerPath.parent_path() / dirSpecifier;
        const std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
        out = ec ? candidate : resolved;
    } else {
        // A bare specifier names a PACKAGE, and walking node_modules for a
        // directory is a different question from resolving one to a file —
        // `exports` maps names, not folders. A glob over one is refused rather
        // than guessed at.
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_directory(out, ec);
}

bool resolveSpecifier(const std::string& specifier, const std::filesystem::path& importerPath,
                      Span span, DiagnosticSink& diags, std::filesystem::path& out,
                      const std::vector<ModuleRoot>& moduleRoots,
                      const std::vector<std::string>& extraExtensions) {
    Request request;
    request.specifier = specifier;
    request.importer = importerPath;
    request.extraExtensions = extraExtensions;
    return resolveSpecifier(request, moduleRoots, span, diags, out);
}

bool resolveSpecifier(const Request& request, const std::vector<ModuleRoot>& moduleRoots,
                      Span span, DiagnosticSink& diags, std::filesystem::path& out) {
    const std::string& specifier = request.specifier;
    if (specifier.empty()) {
        diags.error(span, "empty module specifier");
        return false;
    }

    const ModuleRoot* bestRoot = longestMatchingRoot(specifier, moduleRoots);
    if (bestRoot) {
        std::filesystem::path resolved = underRoot(*bestRoot, specifier);
        complete(request, resolved);
        if (!requireExistingFile(resolved, "module specifier \"" + specifier + "\" from root \"" +
                                               bestRoot->prefix + "\"",
                                 span, diags, request.extraExtensions, request.anyFile)) {
            return false;
        }
        out = std::move(resolved);
        return true;
    }

    const std::string said =
        "module specifier \"" + specifier + "\" from " + request.importer.string();
    if (specifier.rfind("node:", 0) == 0) {
        diags.error(span, "cannot resolve " + said + ": " +
                              builtinMessage(specifier, nodeBuiltinName(specifier)));
        return false;
    }

    const bool absolute = request.kind == RequestKind::Require && isAbsolute(specifier);
    if (!isRelative(specifier) && !absolute) {
        std::filesystem::path configured;
        if (!isAbsolute(specifier) && resolveConfiguredPath(request, configured)) {
            if (!requireExistingFile(configured, said, span, diags, request.extraExtensions,
                                     request.anyFile)) {
                return false;
            }
            out = std::move(configured);
            return true;
        }
        if (const char* kind = unsupportedSpecifierKind(specifier)) {
            std::string known;
            for (const ModuleRoot& root : moduleRoots) known += (known.empty() ? "" : ", ") + root.prefix;
            const bool served = specifier[0] == '/' && specifier.rfind("//", 0) != 0;
            const std::string hint = served ? "; " + servedPathHint(specifier, request.importer) : "";
            diags.error(span, "unsupported module specifier \"" + specifier + "\": it is " + kind +
                                  ", which bronze does not resolve" +
                                  (known.empty() ? "; a relative path (./ or ../) does"
                                                 : "; what does: a relative path (./ or ../), or one "
                                                   "that begins " + known) +
                                  hint);
            return false;
        }
        if (isHostPackage(specifier)) {
            if (request.kind == RequestKind::Import) {
                out = hostModulePath(specifier);
                return true;
            }
            diags.error(span, "cannot resolve " + said +
                                  ": the package is a native addon built for node, whose ABI bronze does "
                                  "not have, and the host has no module of its name");
            return false;
        }
        Request asked = request;
        Resolution found;
        if (replacePackageForBrowser(request, asked.specifier, found.path) != BrowserPackage::File) {
            found = resolvePackage(asked);
            if (found.ok() && !request.anyFile) replaceFileForBrowser(found.path);
        }
        if (isEmptyModule(found.path)) {
            out = std::move(found.path);
            return true;
        }
        if (!found.ok()) {
            // A package of a built-in module's name (`buffer`, `events`) is the
            // package; only where there is none does the name mean node's.
            const std::string_view builtin = nodeBuiltinName(specifier);
            diags.error(span, "cannot resolve " + said + ": " +
                                  (builtin.empty() ? found.error : builtinMessage(specifier, builtin)));
            return false;
        }
        if (!requireExistingFile(found.path, said, span, diags, request.extraExtensions,
                                 request.anyFile)) {
            return false;
        }
        out = std::move(found.path);
        return true;
    }

    std::error_code ec;
    // An absolute specifier replaces the directory it is joined to.
    std::filesystem::path candidate = request.importer.parent_path() / specifier;
    // `weakly_canonical` and not `canonical`: the file may not exist, and the
    // error below has to be able to print the path it looked for. It is also
    // what makes `./a.js` and `./sub/../a.js` one module rather than two —
    // "a file imported twice is instantiated once" is a property of this key.
    std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) resolved = candidate;
    complete(request, resolved);
    if (!request.anyFile) replaceFileForBrowser(resolved);
    if (isEmptyModule(resolved)) {
        out = std::move(resolved);
        return true;
    }

    if (!requireExistingFile(resolved, said, span, diags, request.extraExtensions,
                             request.anyFile)) {
        return false;
    }
    out = std::move(resolved);
    return true;
}

}  // namespace bronze::modules
