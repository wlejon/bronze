// The package half of node's resolution algorithm (nodejs.org/api/esm.html,
// "Resolution Algorithm Specification"; its function names are kept in the
// comments). A step that fails says which file and which key said no, because
// "not found" alone sends its reader to the wrong package.
//
// The conditions are a browser's rather than node's: bronze has no `node:`
// modules, so a package's `node` entry is one it could not load, and packages
// that ship both put what bronze runs under `browser` or `default`.

#include "modules/node_resolve.h"

#include <algorithm>
#include <array>
#include <optional>

#include "modules/json_file.h"
#include "modules/resolve.h"

namespace bronze::modules {

namespace {

namespace fs = std::filesystem;

bool isFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

fs::path realPath(const fs::path& path) {
    std::error_code ec;
    fs::path out = fs::weakly_canonical(path, ec);
    return ec ? path : out;
}

bool startsWith(std::string_view s, std::string_view prefix) {
    return s.substr(0, prefix.size()) == prefix;
}

bool endsWith(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

Resolution fail(std::string code, std::string error) {
    Resolution r;
    r.code = std::move(code);
    r.error = std::move(error);
    return r;
}

struct Manifest {
    fs::path file;
    json::ValuePtr json;
};

// Null `json` with an empty `error` when there is no such file.
Manifest readManifest(const fs::path& file, std::string& error) {
    Manifest m;
    m.file = file;
    std::string text;
    if (!isFile(file)) return m;
    if (!readTextFile(file, text)) {
        error = "cannot read " + file.string();
        return m;
    }
    if (startsWith(text, "\xEF\xBB\xBF")) text.erase(0, 3);
    std::string jsonError;
    m.json = json::parse(jsonUnits(text), jsonError);
    if (!m.json) {
        error = file.string() + " is not valid JSON: " + jsonError;
    } else if (m.json->kind != json::Value::Kind::Object) {
        error = file.string() + " is " + jsonKindName(*m.json) + " rather than an object";
        m.json.reset();
    }
    return m;
}

struct Conditions {
    const Request& request;

    bool has(const std::string& name) const {
        if (name == "default" || name == "browser" || name == "bronze" || name == "module-sync") {
            return true;
        }
        if (name == "import") return request.kind == RequestKind::Import;
        if (name == "require") return request.kind == RequestKind::Require;
        if (name == "development") return request.development;
        if (name == "production") return !request.development;
        return std::find(request.conditions.begin(), request.conditions.end(), name) !=
               request.conditions.end();
    }
    std::string list() const {
        std::string out = request.kind == RequestKind::Import ? "import" : "require";
        out += request.development ? ", development" : ", production";
        out += ", browser, bronze, module-sync";
        for (const auto& c : request.conditions) out += ", " + c;
        return out + ", default";
    }
};

// What one target of a map came to. Only `None` lets the search go on to the
// next condition: a `null` target blocks the subpath.
struct Target {
    enum class Kind { None, Blocked, Path, Package, Invalid } kind = Kind::None;
    std::string text;  // package-relative path, a bare specifier, or a message
};

std::string withPattern(std::string text, const std::string& match, bool isPattern) {
    if (!isPattern) return text;
    std::string out;
    for (const char c : text) {
        if (c == '*') out += match;
        else out += c;
    }
    return out;
}

// A target may not climb out of its package or into another's.
bool hasInvalidSegment(std::string_view path) {
    size_t begin = 0;
    while (begin <= path.size()) {
        size_t end = path.find_first_of("/\\", begin);
        if (end == std::string_view::npos) end = path.size();
        const std::string_view segment = path.substr(begin, end - begin);
        if (segment == "." || segment == ".." || segment == "node_modules") return true;
        begin = end + 1;
    }
    return false;
}

// PACKAGE_TARGET_RESOLVE.
Target resolveTarget(const json::Value& value, const std::string& match, bool isPattern,
                     bool isImports, const Conditions& conditions) {
    switch (value.kind) {
        case json::Value::Kind::String: {
            const std::string text = jsonUtf8(value.text);
            if (!startsWith(text, "./")) {
                const bool bare = isImports && !text.empty() && !startsWith(text, "../") &&
                                  text[0] != '/' && text.find("://") == std::string::npos;
                if (bare) return {Target::Kind::Package, withPattern(text, match, isPattern)};
                return {Target::Kind::Invalid,
                        "the target \"" + text + "\", which is not a path beginning with \"./\""};
            }
            if (hasInvalidSegment(std::string_view(text).substr(2)) ||
                (isPattern && hasInvalidSegment(match))) {
                return {Target::Kind::Invalid,
                        "the target \"" + text + "\", which leaves the package"};
            }
            return {Target::Kind::Path, withPattern(text, match, isPattern)};
        }
        case json::Value::Kind::Object:
            for (const auto& m : value.members) {
                if (!conditions.has(jsonUtf8(m.key))) continue;
                Target t = resolveTarget(*m.value, match, isPattern, isImports, conditions);
                if (t.kind != Target::Kind::None) return t;
            }
            return {};
        case json::Value::Kind::Array: {
            Target last;
            for (const auto& e : value.elements) {
                Target t = resolveTarget(*e, match, isPattern, isImports, conditions);
                if (t.kind == Target::Kind::Path || t.kind == Target::Kind::Package) return t;
                if (t.kind != Target::Kind::None) last = std::move(t);
            }
            return last;
        }
        case json::Value::Kind::Null: return {Target::Kind::Blocked, {}};
        default:
            return {Target::Kind::Invalid,
                    std::string(jsonKindName(value)) + ", which names no file"};
    }
}

// PACKAGE_IMPORTS_EXPORTS_RESOLVE: the exact key, else the most specific
// pattern (PATTERN_KEY_COMPARE: the longest text before the `*`, then the
// longest key).
Target matchKey(const json::Value& map, const std::string& key, bool isImports,
                const Conditions& conditions, bool& matched) {
    matched = true;
    if (key.find('*') == std::string::npos) {
        if (const json::Value* exact = jsonMember(map, key)) {
            return resolveTarget(*exact, "", false, isImports, conditions);
        }
    }
    const json::Value* best = nullptr;
    std::string bestKey;
    std::string bestMatch;
    size_t bestBase = 0;
    for (const auto& m : map.members) {
        const std::string pattern = jsonUtf8(m.key);
        const size_t star = pattern.find('*');
        if (star == std::string::npos || pattern.find('*', star + 1) != std::string::npos) continue;
        const std::string_view base = std::string_view(pattern).substr(0, star);
        const std::string_view trailer = std::string_view(pattern).substr(star + 1);
        if (!startsWith(key, base) || key == base || !endsWith(key, trailer) ||
            key.size() < pattern.size()) {
            continue;
        }
        if (best && (star < bestBase || (star == bestBase && pattern.size() <= bestKey.size()))) {
            continue;
        }
        best = m.value.get();
        bestKey = pattern;
        bestBase = star;
        bestMatch = key.substr(star, key.size() - star - trailer.size());
    }
    if (!best) {
        matched = false;
        return {};
    }
    return resolveTarget(*best, bestMatch, true, isImports, conditions);
}

std::string keysOf(const json::Value& map) {
    std::string out;
    for (const auto& m : map.members) out += (out.empty() ? "" : ", ") + jsonUtf8(m.key);
    return out;
}

// A target inside `dir`, which has to exist exactly as written.
Resolution fileInPackage(const fs::path& dir, const std::string& target, const std::string& said) {
    fs::path path = realPath(dir / target);
    if (!isFile(path) && !sourceForOutput(path)) {
        return fail("ERR_MODULE_NOT_FOUND", said + " names " + path.string() + ", which is no file");
    }
    Resolution r;
    r.path = std::move(path);
    return r;
}

// PACKAGE_EXPORTS_RESOLVE.
Resolution resolveExports(const Manifest& manifest, const json::Value& exports,
                          const std::string& subpath, const Request& request) {
    const std::string where = "\"exports\" in " + manifest.file.string();
    const Conditions conditions{request};
    size_t dotted = 0;
    for (const auto& m : exports.members) {
        if (!m.key.empty() && m.key[0] == u'.') ++dotted;
    }
    if (dotted != 0 && dotted != exports.members.size()) {
        return fail("ERR_INVALID_PACKAGE_CONFIG",
                    where + " mixes \"./\" subpath keys with condition keys, which names two "
                            "different maps at once");
    }
    Target target;
    bool matched = true;
    if (dotted == 0) {
        // The whole value is the entry for ".", and nothing else is exported.
        matched = subpath == ".";
        if (matched) target = resolveTarget(exports, "", false, false, conditions);
    } else {
        target = matchKey(exports, subpath, false, conditions, matched);
    }
    const std::string shown = "\"" + subpath + "\"";
    switch (target.kind) {
        case Target::Kind::Path:
            return fileInPackage(manifest.file.parent_path(), target.text, where + " for " + shown);
        case Target::Kind::Blocked:
            return fail("ERR_PACKAGE_PATH_NOT_EXPORTED",
                        where + " maps " + shown + " to null, which says it is not importable");
        case Target::Kind::Invalid:
            return fail("ERR_INVALID_PACKAGE_TARGET",
                        where + " maps " + shown + " to " + target.text);
        default: break;
    }
    if (matched && !(dotted == 0 && subpath != ".")) {
        return fail("ERR_PACKAGE_PATH_NOT_EXPORTED",
                    where + " has no target for " + shown + " under the conditions " +
                        conditions.list());
    }
    return fail("ERR_PACKAGE_PATH_NOT_EXPORTED",
                where + " does not export " + shown +
                    (dotted ? "; it exports " + keysOf(exports) : "; it exports only \".\""));
}

// `lib`, `@scope/lib` and the path inside it, spelled as an exports key.
bool splitPackageName(const std::string& specifier, std::string& package, std::string& subpath) {
    size_t cut = specifier.find('/');
    if (specifier[0] == '@') {
        if (cut == std::string::npos) return false;
        cut = specifier.find('/', cut + 1);
    }
    package = specifier.substr(0, cut);
    subpath = cut == std::string::npos ? "." : "." + specifier.substr(cut);
    return !package.empty() && package[0] != '.' && package.find('\\') == std::string::npos &&
           package.find('%') == std::string::npos;
}

// A package without an exports map: its entry (`browser`, `module` for an
// import, `main`) as the CommonJS loader completes it, then an index file; a
// subpath is a path.
Resolution resolveLegacy(const fs::path& dir, const Manifest& manifest, const std::string& subpath,
                         const Request& request) {
    Resolution r;
    if (subpath != ".") {
        fs::path path = realPath(dir / subpath);
        if (isFile(path) || sourceForOutput(path) ||
            (completes(request) && completePath(path, request.extraExtensions))) {
            r.path = realPath(path);
            return r;
        }
        std::string message = path.string() + " is no file";
        fs::path completed = realPath(dir / subpath);
        if (completePath(completed, request.extraExtensions)) {
            message += "; an import must name it in full, as " + completed.string();
        }
        return fail("ERR_MODULE_NOT_FOUND", message);
    }
    const auto field = [&](const char* name) {
        return manifest.json ? jsonText(jsonMember(*manifest.json, name)) : std::string();
    };
    const std::string main = field("main");
    // A require() keeps to `main`: beside an ES module it would be a second
    // instance of the package.
    const std::string entries[] = {
        field("browser"), request.kind == RequestKind::Import ? field("module") : std::string(), main};
    for (const std::string& entry : entries) {
        if (entry.empty()) continue;
        fs::path path = realPath(dir / entry);
        if (isFile(path) || sourceForOutput(path) || completePath(path, request.extraExtensions)) {
            r.path = realPath(path);
            return r;
        }
    }
    fs::path index = dir / "index";
    if (completePath(index, request.extraExtensions)) {
        r.path = realPath(index);
        return r;
    }
    return fail("ERR_MODULE_NOT_FOUND",
                dir.string() + (main.empty() ? " has no \"exports\", no \"main\" and no index file"
                                             : " has the \"main\" \"" + main +
                                                   "\", which is no file, and no index file"));
}

// PACKAGE_RESOLVE for a bare specifier.
Resolution resolveBare(const Request& request, const std::string& specifier) {
    std::string package;
    std::string subpath;
    if (!splitPackageName(specifier, package, subpath)) {
        return fail("ERR_INVALID_MODULE_SPECIFIER",
                    "\"" + specifier + "\" names no package" +
                        (specifier[0] == '@' ? " (a scoped name has two parts, \"@scope/name\")"
                                             : ""));
    }
    if (endsWith(subpath, "/")) {
        return fail("ERR_UNSUPPORTED_DIR_IMPORT",
                    "\"" + specifier + "\" ends in a slash, which names a directory");
    }

    // PACKAGE_SELF_RESOLVE: a package reaches its own exports by its name.
    fs::path own;
    std::string error;
    if (packageScope(request.importer, own)) {
        const Manifest manifest = readManifest(own, error);
        if (!error.empty()) return fail("ERR_INVALID_PACKAGE_CONFIG", error);
        const json::Value* exports = manifest.json ? jsonMember(*manifest.json, "exports") : nullptr;
        if (exports && exports->kind != json::Value::Kind::Null &&
            jsonText(jsonMember(*manifest.json, "name")) == package) {
            return resolveExports(manifest, *exports, subpath, request);
        }
    }

    std::string searched;
    for (fs::path dir = request.importer.parent_path();; dir = dir.parent_path()) {
        if (dir.filename() != "node_modules") {
            const fs::path candidate = dir / "node_modules" / package;
            std::error_code ec;
            if (fs::is_directory(candidate, ec)) {
                const Manifest manifest = readManifest(candidate / "package.json", error);
                if (!error.empty()) return fail("ERR_INVALID_PACKAGE_CONFIG", error);
                const json::Value* exports =
                    manifest.json ? jsonMember(*manifest.json, "exports") : nullptr;
                if (exports && exports->kind != json::Value::Kind::Null) {
                    return resolveExports(manifest, *exports, subpath, request);
                }
                return resolveLegacy(candidate, manifest, subpath, request);
            }
            // `require("lib")` also finds `node_modules/lib.js`.
            fs::path file = candidate;
            if (request.kind == RequestKind::Require && subpath == "." &&
                completePath(file, request.extraExtensions)) {
                Resolution r;
                r.path = realPath(file);
                return r;
            }
            searched += "\n    " + candidate.string();
        }
        if (dir == dir.parent_path() || dir.empty()) break;
    }
    return fail(request.kind == RequestKind::Require ? "MODULE_NOT_FOUND" : "ERR_MODULE_NOT_FOUND",
                "no package named \"" + package +
                    "\" in any node_modules on the way up. Looked at:" + searched);
}

// PACKAGE_IMPORTS_RESOLVE for `#name`.
Resolution resolveImports(const Request& request) {
    const std::string& name = request.specifier;
    if (name == "#" || startsWith(name, "#/")) {
        return fail("ERR_INVALID_MODULE_SPECIFIER", "\"" + name + "\" is not a valid imports name");
    }
    fs::path own;
    std::string error;
    Manifest manifest;
    if (packageScope(request.importer, own)) manifest = readManifest(own, error);
    if (!error.empty()) return fail("ERR_INVALID_PACKAGE_CONFIG", error);
    const json::Value* imports = manifest.json ? jsonMember(*manifest.json, "imports") : nullptr;
    if (!imports || imports->kind != json::Value::Kind::Object) {
        return fail("ERR_PACKAGE_IMPORT_NOT_DEFINED",
                    manifest.json ? manifest.file.string() + " has no \"imports\" map"
                                  : "no package.json governs " + request.importer.string());
    }
    const std::string where = "\"imports\" in " + manifest.file.string();
    const Conditions conditions{request};
    bool matched = false;
    const Target target = matchKey(*imports, name, true, conditions, matched);
    switch (target.kind) {
        case Target::Kind::Path:
            return fileInPackage(manifest.file.parent_path(), target.text,
                                 where + " for \"" + name + "\"");
        case Target::Kind::Package: {
            if (!nodeBuiltinName(target.text).empty()) {
                return fail("ERR_UNKNOWN_BUILTIN_MODULE", where + " maps \"" + name +
                                                              "\" to node's \"" + target.text +
                                                              "\", which bronze does not have");
            }
            return resolveBare(request, target.text);
        }
        case Target::Kind::Blocked:
            return fail("ERR_PACKAGE_IMPORT_NOT_DEFINED", where + " maps \"" + name + "\" to null");
        case Target::Kind::Invalid:
            return fail("ERR_INVALID_PACKAGE_TARGET",
                        where + " maps \"" + name + "\" to " + target.text);
        case Target::Kind::None: break;
    }
    return fail("ERR_PACKAGE_IMPORT_NOT_DEFINED",
                matched ? where + " has no target for \"" + name + "\" under the conditions " +
                              conditions.list()
                        : where + " does not define \"" + name + "\"; it defines " +
                              keysOf(*imports));
}

}  // namespace

bool sourceForOutput(fs::path& path) {
    if (isFile(path)) return true;
    static constexpr std::array<std::array<const char*, 3>, 4> kSources = {{
        {".js", ".ts", ".tsx"},
        {".jsx", ".tsx", nullptr},
        {".mjs", ".mts", nullptr},
        {".cjs", ".cts", nullptr},
    }};
    const std::string ext = path.extension().generic_string();
    for (const auto& row : kSources) {
        if (ext != row[0]) continue;
        for (size_t i = 1; i < row.size() && row[i]; ++i) {
            fs::path source = path;
            source.replace_extension(row[i]);
            if (isFile(source)) {
                path = realPath(source);
                return true;
            }
        }
    }
    return false;
}

bool completePath(fs::path& path, const std::vector<std::string>& extraExtensions) {
    // Node's own three first, so that a published package means what it does
    // there; the sources a build would have turned into them after.
    static constexpr const char* kExtensions[] = {".js",  ".json", ".node", ".ts",  ".tsx",
                                                  ".jsx", ".mjs",  ".cjs",  ".mts", ".cts"};
    const auto withExtension = [&](const fs::path& base, fs::path& out) {
        for (const char* ext : kExtensions) {
            fs::path candidate = fs::path(base).concat(ext);
            if (isFile(candidate)) {
                out = std::move(candidate);
                return true;
            }
        }
        for (const std::string& ext : extraExtensions) {
            fs::path candidate = fs::path(base).concat(ext);
            if (isFile(candidate)) {
                out = std::move(candidate);
                return true;
            }
        }
        return false;
    };
    if (isFile(path) || sourceForOutput(path)) return true;
    fs::path found;
    if (withExtension(path, found)) {
        path = realPath(found);
        return true;
    }
    std::error_code ec;
    if (!fs::is_directory(path, ec)) return false;
    std::string error;
    const Manifest manifest = readManifest(path / "package.json", error);
    const std::string main = manifest.json ? jsonText(jsonMember(*manifest.json, "main")) : "";
    if (!main.empty()) {
        fs::path entry = realPath(path / main);
        if (isFile(entry) || withExtension(entry, entry) || withExtension(entry / "index", entry)) {
            path = realPath(entry);
            return true;
        }
    }
    if (withExtension(path / "index", found)) {
        path = realPath(found);
        return true;
    }
    return false;
}

bool completes(const Request& request) {
    return request.kind == RequestKind::Require ||
           (request.config != nullptr && request.config->completesPaths) ||
           isBundledPackage(request.importer);
}

bool resolveConfiguredPath(const Request& request, fs::path& out) {
    if (!request.config) return false;
    const ProjectConfig& config = *request.config;
    const auto accept = [&](fs::path path) {
        path = realPath(path);
        if (!isFile(path) && !sourceForOutput(path) &&
            !(completes(request) && completePath(path, request.extraExtensions))) {
            return false;
        }
        out = realPath(path);
        return true;
    };
    // The exact pattern, else the one with the longest text before its `*`.
    const std::vector<fs::path>* targets = nullptr;
    std::string match;
    size_t best = 0;
    for (const auto& [pattern, to] : config.paths) {
        const size_t star = pattern.find('*');
        if (star == std::string::npos) {
            if (pattern != request.specifier) continue;
            targets = &to;
            match.clear();
            break;
        }
        const std::string_view base = std::string_view(pattern).substr(0, star);
        const std::string_view trailer = std::string_view(pattern).substr(star + 1);
        if (request.specifier.size() < base.size() + trailer.size() ||
            !startsWith(request.specifier, base) || !endsWith(request.specifier, trailer) ||
            (targets && star <= best)) {
            continue;
        }
        targets = &to;
        best = star;
        match = request.specifier.substr(star, request.specifier.size() - star - trailer.size());
    }
    if (targets) {
        for (const fs::path& target : *targets) {
            if (accept(fs::path(withPattern(target.generic_string(), match, true)))) return true;
        }
    }
    return !config.baseUrl.empty() && accept(config.baseUrl / request.specifier);
}

std::string_view nodeBuiltinName(std::string_view specifier) {
    static constexpr std::string_view kNames[] = {
        "assert",         "async_hooks",    "buffer",      "child_process", "cluster",
        "console",        "constants",      "crypto",      "dgram",         "diagnostics_channel",
        "dns",            "domain",         "events",      "fs",            "http",
        "http2",          "https",          "inspector",   "module",        "net",
        "os",             "path",           "perf_hooks",  "process",       "punycode",
        "querystring",    "readline",       "repl",        "stream",        "string_decoder",
        "sys",            "timers",         "tls",         "trace_events",  "tty",
        "url",            "util",           "v8",          "vm",            "wasi",
        "worker_threads", "zlib",
    };
    if (startsWith(specifier, "node:")) return specifier.substr(5);
    const std::string_view head = specifier.substr(0, specifier.find('/'));
    for (const std::string_view name : kNames) {
        if (head == name) return specifier;
    }
    return {};
}

bool isHostPackage(std::string_view specifier) { return specifier == "better-sqlite3"; }

namespace {
constexpr std::string_view kHostModulePrefix = "(host module ";
}

fs::path hostModulePath(std::string_view name) {
    return fs::path(std::string(kHostModulePrefix) + std::string(name) + ")");
}

std::string hostModuleName(const fs::path& path) {
    const std::string text = path.generic_string();
    if (!startsWith(text, kHostModulePrefix) || text.back() != ')') return {};
    return text.substr(kHostModulePrefix.size(), text.size() - kHostModulePrefix.size() - 1);
}

bool packageScope(const fs::path& file, fs::path& manifest) {
    for (fs::path dir = file.parent_path();; dir = dir.parent_path()) {
        if (dir.empty() || dir.filename() == "node_modules") return false;
        if (isFile(dir / "package.json")) {
            manifest = dir / "package.json";
            return true;
        }
        if (dir == dir.parent_path()) return false;
    }
}

std::string packageType(const fs::path& file) {
    fs::path own;
    if (!packageScope(file, own)) return {};
    std::string error;
    const Manifest manifest = readManifest(own, error);
    return manifest.json ? jsonText(jsonMember(*manifest.json, "type")) : std::string();
}

Resolution resolvePackage(const Request& request) {
    if (request.specifier[0] == '#') return resolveImports(request);
    return resolveBare(request, request.specifier);
}

}  // namespace bronze::modules
