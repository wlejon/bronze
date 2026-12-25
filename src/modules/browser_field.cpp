// package.json's `browser` map: the files and packages one package replaces
// when it is not running in node, `false` among them for "nothing". bronze
// provides no `node:` modules, so it is the reader such a map is written for.

#include <optional>

#include "modules/json_file.h"
#include "modules/node_resolve.h"
#include "modules/project_config.h"

namespace bronze::modules {

namespace {

namespace fs = std::filesystem;

// The governing package.json of `file`, parsed, or null. An invalid one is
// reported where a package is resolved through it.
json::ValuePtr manifestAbove(const fs::path& file, std::string_view mentions, fs::path& dir) {
    fs::path path;
    if (!packageScope(file, path)) return nullptr;
    dir = path.parent_path();
    std::string text;
    // Most have no such field, and this is asked for every import.
    if (!readTextFile(path, text) || text.find(mentions) == std::string::npos) return nullptr;
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    std::string error;
    return json::parse(jsonUnits(text), error);
}

bool isInsidePath(const std::string& key) { return key.compare(0, 2, "./") == 0; }

// Whether the map's `key` names the file `relative` (without a "./"). Only a
// key written as a path may leave out what require() would complete, or
// "fs": false would take the package's own fs.js.
bool namesFile(const std::string& key, const std::string& relative) {
    if (!isInsidePath(key)) return key == relative;
    const std::string name = key.substr(2);
    return name == relative || name + ".js" == relative || name + ".json" == relative ||
           name + "/index.js" == relative;
}

fs::path insidePackage(const fs::path& dir, const std::string& target) {
    fs::path path = dir / target;
    completePath(path, {});
    std::error_code ec;
    fs::path canonical = fs::weakly_canonical(path, ec);
    return ec ? path : canonical;
}

}  // namespace

bool isEmptyModule(const fs::path& path) { return path == fs::path(kEmptyModulePath); }

void replaceFileForBrowser(fs::path& path) {
    fs::path dir;
    const json::ValuePtr manifest = manifestAbove(path, "\"browser\"", dir);
    const json::Value* map = manifest ? jsonMember(*manifest, "browser") : nullptr;
    if (!map || map->kind != json::Value::Kind::Object) return;
    std::error_code ec;
    const fs::path base = fs::weakly_canonical(dir, ec);
    const std::string relative = path.lexically_relative(ec ? dir : base).generic_string();
    for (const auto& m : map->members) {
        if (!namesFile(jsonUtf8(m.key), relative)) continue;
        if (m.value->kind == json::Value::Kind::String) {
            path = insidePackage(dir, jsonUtf8(m.value->text));
        } else if (m.value->kind == json::Value::Kind::Bool && !m.value->boolean) {
            path = kEmptyModulePath;
        }
        return;
    }
}

BrowserPackage replacePackageForBrowser(const Request& request, std::string& specifier,
                                        fs::path& path) {
    fs::path dir;
    const json::ValuePtr manifest = manifestAbove(request.importer, "\"browser\"", dir);
    const json::Value* map = manifest ? jsonMember(*manifest, "browser") : nullptr;
    const json::Value* to = map ? jsonMember(*map, request.specifier) : nullptr;
    if (!to) return BrowserPackage::Same;
    if (to->kind == json::Value::Kind::Bool && !to->boolean) {
        path = kEmptyModulePath;
        return BrowserPackage::File;
    }
    const std::string target = jsonText(to);
    if (target.empty() || target == request.specifier) return BrowserPackage::Same;
    if (target.compare(0, 1, ".") != 0) {
        specifier = target;
        return BrowserPackage::Renamed;
    }
    path = insidePackage(dir, target);
    return BrowserPackage::File;
}

bool isBundledPackage(const fs::path& file) {
    if (!isInNodeModules(file)) return false;
    fs::path dir;
    const json::ValuePtr manifest = manifestAbove(file, "\"module\"", dir);
    return manifest && !jsonText(jsonMember(*manifest, "module")).empty();
}

}  // namespace bronze::modules
