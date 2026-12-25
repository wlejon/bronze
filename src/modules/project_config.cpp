// Reading a tsconfig.json: `extends` first, base before derived, then the
// options of this file over them. A path is resolved against the file that
// wrote it, which is why the merge keeps absolute paths and not text.

#include "modules/project_config.h"

#include <algorithm>
#include <optional>
#include <set>

#include "modules/json_file.h"

namespace bronze::modules {

namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxExtends = 32;

std::string lower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

fs::path realPath(const fs::path& path) {
    std::error_code ec;
    fs::path out = fs::weakly_canonical(path, ec);
    return ec ? path : out;
}

bool isFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

// What the merge has seen so far, for the options whose default depends on
// another option.
struct Merged {
    ProjectConfig config;
    std::optional<bool> defineFields;
    std::string target;
    std::string module;
    std::string moduleResolution;
    std::string jsx;
    bool namesFactory = false;
    std::set<std::string> visited;
};

// `extends` names a file, relative or through node_modules; the `.json` and,
// for a package, the `tsconfig.json` may be left off.
bool findExtended(const std::string& name, const fs::path& fromDir, fs::path& out) {
    const auto pick = [&](const fs::path& base) {
        std::error_code ec;
        for (const fs::path& candidate :
             {base, fs::path(base).concat(".json"), base / "tsconfig.json"}) {
            if (fs::is_regular_file(candidate, ec)) {
                out = realPath(candidate);
                return true;
            }
        }
        return false;
    };
    if (name.empty()) return false;
    if (name[0] == '.' || fs::path(name).is_absolute()) return pick(fromDir / name);
    for (fs::path dir = fromDir;; dir = dir.parent_path()) {
        if (pick(dir / "node_modules" / name)) return true;
        if (dir == dir.parent_path() || dir.empty()) return false;
    }
}

// `${configDir}` is the directory of the configuration that was asked for,
// not of the base that mentions it.
fs::path configPath(std::string text, const fs::path& dir, const fs::path& rootDir) {
    static const std::string kConfigDir = "${configDir}";
    if (text.rfind(kConfigDir, 0) == 0) {
        text.erase(0, kConfigDir.size());
        while (!text.empty() && (text[0] == '/' || text[0] == '\\')) text.erase(0, 1);
        return realPath(rootDir / text);
    }
    return realPath(dir / text);
}

// A `paths` target may hold a `*`, which weakly_canonical must not see on a
// system where it is no file name character.
fs::path targetPath(const std::string& text, const fs::path& base, const fs::path& rootDir) {
    if (text.rfind("${configDir}", 0) == 0) return configPath(text, base, rootDir);
    const fs::path given(text);
    return (given.is_absolute() ? given : base / given).lexically_normal();
}

bool readInto(Merged& merged, const fs::path& file, const fs::path& rootDir, size_t depth,
              std::string& error) {
    const std::string shown = file.generic_string();
    if (depth > kMaxExtends || !merged.visited.insert(shown).second) {
        error = shown + " extends itself";
        return false;
    }
    std::string text;
    if (!readTextFile(file, text)) {
        error = "cannot read " + shown;
        return false;
    }
    std::string jsonError;
    const json::ValuePtr root = json::parse(jsonUnits(blankJsonComments(text)), jsonError);
    if (!root) {
        error = shown + " is not valid JSON: " + jsonError;
        return false;
    }
    if (root->kind != json::Value::Kind::Object) {
        error = shown + " is " + jsonKindName(*root) + " rather than an object";
        return false;
    }
    const fs::path dir = file.parent_path();

    if (const json::Value* extends = jsonMember(*root, "extends")) {
        std::vector<std::string> bases;
        if (extends->kind == json::Value::Kind::String) bases.push_back(jsonText(extends));
        for (const auto& e : extends->elements) bases.push_back(jsonText(e.get()));
        for (const std::string& base : bases) {
            fs::path found;
            if (!findExtended(base, dir, found)) {
                error = shown + " extends \"" + base + "\", which is no file";
                return false;
            }
            if (!readInto(merged, found, rootDir, depth + 1, error)) return false;
            // Two bases of one configuration may share a base of their own.
            merged.visited.erase(found.generic_string());
        }
    }
    merged.config.filesRead.push_back(shown);

    const json::Value* options = jsonMember(*root, "compilerOptions");
    if (!options) return true;
    const auto flag = [&](const char* name) -> std::optional<bool> {
        const json::Value* v = jsonMember(*options, name);
        if (!v || v->kind != json::Value::Kind::Bool) return std::nullopt;
        return v->boolean;
    };
    const auto word = [&](const char* name, std::string& into) {
        const std::string v = jsonText(jsonMember(*options, name));
        if (!v.empty()) into = v;
        return !v.empty();
    };

    ProjectConfig& config = merged.config;
    JsxOptions& jsx = config.source.jsx;
    word("target", merged.target);
    word("module", merged.module);
    word("moduleResolution", merged.moduleResolution);
    word("jsx", merged.jsx);
    word("jsxImportSource", jsx.importSource);
    if (word("jsxFactory", jsx.factory)) merged.namesFactory = true;
    word("jsxFragmentFactory", jsx.fragmentFactory);
    std::string namespaceName;
    if (word("reactNamespace", namespaceName) && !merged.namesFactory) {
        jsx.factory = namespaceName + ".createElement";
        jsx.fragmentFactory = namespaceName + ".Fragment";
    }
    if (const auto v = flag("experimentalDecorators")) config.source.legacyDecorators = *v;
    if (const auto v = flag("emitDecoratorMetadata")) config.source.decoratorMetadata = *v;
    if (const auto v = flag("useDefineForClassFields")) merged.defineFields = *v;
    if (const auto v = flag("resolveJsonModule")) config.resolveJson = *v;

    std::string baseUrl;
    if (word("baseUrl", baseUrl)) config.baseUrl = configPath(baseUrl, dir, rootDir);
    if (const json::Value* paths = jsonMember(*options, "paths")) {
        if (paths->kind != json::Value::Kind::Object) {
            error = "\"paths\" in " + shown + " is " + jsonKindName(*paths) +
                    " rather than an object";
            return false;
        }
        // The whole map replaces an extended one's; targets are relative to
        // baseUrl, or to this file when there is none.
        config.paths.clear();
        const fs::path base = config.baseUrl.empty() ? dir : config.baseUrl;
        for (const auto& m : paths->members) {
            const std::string pattern = jsonUtf8(m.key);
            if (std::count(pattern.begin(), pattern.end(), '*') > 1) {
                error = "the pattern \"" + pattern + "\" in " + shown + " has more than one '*'";
                return false;
            }
            std::vector<fs::path> targets;
            for (const auto& t : m.value->elements) {
                targets.push_back(targetPath(jsonText(t.get()), base, rootDir));
            }
            config.paths.emplace_back(pattern, std::move(targets));
        }
    }
    return true;
}

// useDefineForClassFields follows the target: true from ES2022 on. A
// configuration naming no target compiles for what bronze runs, which defines,
// unless it asks for the legacy decorators, whose libraries were written for
// assignment.
bool definesFields(const Merged& merged) {
    if (merged.defineFields) return *merged.defineFields;
    const std::string target = lower(merged.target);
    if (target.empty()) return !merged.config.source.legacyDecorators;
    if (target == "esnext") return true;
    if (target == "es3" || target == "es5" || target == "es6") return false;
    if (target.rfind("es", 0) != 0) return true;
    int year = 0;
    for (size_t i = 2; i < target.size(); ++i) {
        if (target[i] < '0' || target[i] > '9') return true;
        year = year * 10 + (target[i] - '0');
        if (year > 9999) return true;
    }
    return year >= 2022;
}

void finish(Merged& merged) {
    ProjectConfig& config = merged.config;
    const std::string jsx = lower(merged.jsx);
    if (jsx == "react") {
        config.source.jsx.classic = true;
    } else if (jsx == "react-jsxdev") {
        config.source.jsx.development = true;
    } else if (jsx.empty() && merged.namesFactory) {
        config.source.jsx.classic = true;
    }
    config.source.defineClassFields = definesFields(merged);
    const std::string resolution = lower(merged.moduleResolution);
    const std::string module = lower(merged.module);
    const auto isNode = [](const std::string& s) {
        return s == "nodenext" || (s.rfind("node", 0) == 0 && s.size() > 4 && s != "node10");
    };
    config.completesPaths = resolution.empty() ? !isNode(module) : !isNode(resolution);
    // The one mode in which TypeScript turns resolveJsonModule on by itself.
    if (resolution == "bundler" || module == "preserve") config.resolveJson = true;
}

}  // namespace

bool isInNodeModules(const fs::path& path) {
    return std::any_of(path.begin(), path.end(),
                       [](const fs::path& part) { return part == "node_modules"; });
}

const ProjectConfigs::Entry& ProjectConfigs::load(const fs::path& file) {
    const std::string key = file.generic_string();
    auto known = byFile_.find(key);
    if (known != byFile_.end()) return known->second;
    Entry entry;
    Merged merged;
    merged.config.file = file;
    if (readInto(merged, file, file.parent_path(), 0, entry.error)) {
        finish(merged);
        entry.config = std::make_unique<ProjectConfig>(std::move(merged.config));
    }
    return byFile_.emplace(key, std::move(entry)).first->second;
}

const ProjectConfig* ProjectConfigs::forFile(const fs::path& file, std::string& error) {
    if (isInNodeModules(file)) return nullptr;
    fs::path found = explicit_;
    if (found.empty()) {
        const fs::path start = file.parent_path();
        // A name that is no path (`<eval>`) has nothing beside it.
        if (start.empty() || !start.is_absolute()) return nullptr;
        const std::string startKey = start.generic_string();
        auto known = fileForDir_.find(startKey);
        if (known == fileForDir_.end()) {
            std::string answer;
            for (fs::path dir = start;; dir = dir.parent_path()) {
                if (isFile(dir / "tsconfig.json")) {
                    answer = (dir / "tsconfig.json").generic_string();
                    break;
                }
                if (isFile(dir / "jsconfig.json")) {
                    answer = (dir / "jsconfig.json").generic_string();
                    break;
                }
                if (dir == dir.parent_path()) break;
            }
            known = fileForDir_.emplace(startKey, answer).first;
        }
        if (known->second.empty()) return nullptr;
        found = known->second;
    } else {
        found = realPath(found);
    }
    const Entry& entry = load(found);
    error = entry.error;
    return entry.config.get();
}

std::vector<std::string> ProjectConfigs::filesRead() const {
    std::set<std::string> all;
    for (const auto& [name, entry] : byFile_) {
        if (!entry.config) continue;
        all.insert(entry.config->filesRead.begin(), entry.config->filesRead.end());
    }
    return {all.begin(), all.end()};
}

}  // namespace bronze::modules
