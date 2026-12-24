// A module specifier to a file on disk: which KIND of specifier this is, and
// the one file rule all of them share.
//
// There are three kinds and bronze answers each differently. A RELATIVE
// specifier is joined to the importing file's directory, which is the whole
// algorithm. A BARE specifier is a package, and package.cpp walks
// `node_modules` for it. Everything else — an absolute path, a URL, a `node:`
// builtin, a `#imports` entry — is a named error, because bronze has no answer
// for it and a guess would be a different program.
//
// What no kind does is GUESS: no extension is appended and no directory index
// is looked for. Each of those is a place to pick a different file than the one
// the program meant, and picking wrong there is not a compile error — it is a
// different program.

#include <vector>

#include "modules/modules.h"
#include "modules/resolve.h"

namespace bronze::modules {

namespace {

bool isRelative(const std::string& s) {
    return s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0;
}

// A specifier bronze will not read as a package name, each for its own reason.
// Answering with the empty string means "this is an ordinary bare specifier".
const char* unsupportedSpecifierKind(const std::string& s) {
    if (s[0] == '/' || s[0] == '\\') return "an absolute path";
    if (s.size() >= 3 && s[1] == ':' && (s[2] == '/' || s[2] == '\\')) {
        return "an absolute path";  // a Windows drive letter
    }
    if (s.rfind("#", 0) == 0) {
        return "a `#` import, which names an entry of the package's own \"imports\" map";
    }
    if (s.find("://") != std::string::npos) return "a URL";
    // A scheme with no `//` after it: `node:fs`, `data:text/javascript,...`.
    // Tested before the package split so that `node:fs` is refused as the
    // builtin it is rather than looked for as a package called `node:fs`.
    const size_t colon = s.find(':');
    if (colon != std::string::npos && colon > 0 && s.find('/') > colon) {
        return "a URL scheme (bronze has no builtin modules and no `data:` evaluator)";
    }
    return nullptr;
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
    static const char* const kExtensions[] = {".js", ".mjs", ".ts", ".mts"};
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
                         DiagnosticSink& diags, const std::vector<std::string>& extraExtensions) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
        if (isModuleFileName(path.filename().generic_string(), extraExtensions)) return true;
        // A real file that is not a module. Refused HERE, at the import that
        // named it, because the alternative is to lex it — and a parse error
        // inside a `.gitignore` names the wrong file entirely.
        diags.error(span, "cannot resolve " + what + ": " + path.string() +
                              " is not a JavaScript module (bronze reads .js, .mjs, .ts and "
                              ".mts files)");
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

// TypeScript ESM convention: `import "./foo.js"` resolves to `./foo.ts` (and
// `.mjs` to `.mts`) when the `.js`/`.mjs` file does not exist on disk and the
// corresponding `.ts`/`.mts` file does.
void fallbackJsToTs(std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) return;
    const std::string ext = path.extension().generic_string();
    std::filesystem::path alt = path;
    if (ext == ".js") {
        alt.replace_extension(".ts");
    } else if (ext == ".mjs") {
        alt.replace_extension(".mts");
    } else {
        return;
    }
    if (std::filesystem::is_regular_file(alt, ec)) {
        const std::filesystem::path canon = std::filesystem::weakly_canonical(alt, ec);
        path = ec ? alt : canon;
    }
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
    if (specifier.empty()) {
        diags.error(span, "empty module specifier");
        return false;
    }

    const ModuleRoot* bestRoot = longestMatchingRoot(specifier, moduleRoots);
    if (bestRoot) {
        std::filesystem::path resolved = underRoot(*bestRoot, specifier);
        fallbackJsToTs(resolved);
        if (!requireExistingFile(resolved, "module specifier \"" + specifier + "\" from root \"" +
                                               bestRoot->prefix + "\"",
                                 span, diags, extraExtensions)) {
            return false;
        }
        out = std::move(resolved);
        return true;
    }

    if (!isRelative(specifier)) {
        if (const char* kind = unsupportedSpecifierKind(specifier)) {
            std::string known;
            for (const ModuleRoot& root : moduleRoots) known += (known.empty() ? "" : ", ") + root.prefix;
            diags.error(span, "unsupported module specifier \"" + specifier + "\": it is " + kind +
                                  ", which bronze does not resolve" +
                                  (known.empty() ? "; a relative path (./ or ../) does"
                                                 : "; what does: a relative path (./ or ../), or one "
                                                   "that begins " + known));
            return false;
        }
        return resolvePackageSpecifier(specifier, importerPath, span, diags, out, extraExtensions);
    }

    std::error_code ec;
    std::filesystem::path candidate = importerPath.parent_path() / specifier;
    // `weakly_canonical` and not `canonical`: the file may not exist, and the
    // error below has to be able to print the path it looked for. It is also
    // what makes `./a.js` and `./sub/../a.js` one module rather than two —
    // "a file imported twice is instantiated once" is a property of this key.
    std::filesystem::path resolved = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) resolved = candidate;
    fallbackJsToTs(resolved);

    if (!requireExistingFile(resolved, "module specifier \"" + specifier + "\" from " +
                                           importerPath.string(),
                             span, diags, extraExtensions)) {
        return false;
    }
    out = std::move(resolved);
    return true;
}

}  // namespace bronze::modules
