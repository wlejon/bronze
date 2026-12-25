// What a module-graph load depended on besides its files' texts, and the
// re-check that it still holds (modules.h, DependencyLog).

#include <algorithm>
#include <cstdint>

#include "modules/json_file.h"
#include "modules/modules.h"
#include "modules/project_config.h"
#include "modules/resolve.h"

namespace bronze::modules {

namespace {

// 64-bit FNV-1a: a change detector over a few kilobytes of configuration.
void mix(uint64_t& hash, std::string_view text) {
    for (const char c : text) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 0x100000001b3ULL;
    }
    // The end of one text is not the start of the next.
    hash ^= 0x1ff;
    hash *= 0x100000001b3ULL;
}

void putNumber(std::string& out, size_t n) {
    out += std::to_string(n);
    out += ':';
}

void putText(std::string& out, std::string_view text) {
    putNumber(out, text.size());
    out.append(text.data(), text.size());
}

struct Reader {
    std::string_view rest;
    bool ok = true;

    size_t number() {
        size_t n = 0;
        size_t i = 0;
        while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9' && i < 12) {
            n = n * 10 + static_cast<size_t>(rest[i++] - '0');
        }
        if (i == 0 || i >= rest.size() || rest[i] != ':') {
            ok = false;
            return 0;
        }
        rest.remove_prefix(i + 1);
        return n;
    }
    std::string text() {
        const size_t n = number();
        if (!ok || n > rest.size()) {
            ok = false;
            return {};
        }
        std::string out(rest.substr(0, n));
        rest.remove_prefix(n);
        return out;
    }
    // A count of things that each take at least two bytes.
    size_t count() {
        const size_t n = number();
        if (n > rest.size() / 2) ok = false;
        return ok ? n : 0;
    }
};

void putTexts(std::string& out, const std::vector<std::string>& texts) {
    putNumber(out, texts.size());
    for (const auto& t : texts) putText(out, t);
}

std::vector<std::string> readTexts(Reader& in) {
    std::vector<std::string> out(in.count());
    for (auto& t : out) t = in.text();
    return out;
}

}  // namespace

std::string CompileSettings::key() const {
    std::string out;
    putText(out, tsconfigPath);
    putTexts(out, conditions);
    putNumber(out, (development ? 1u : 0u) | (commonJsEntry ? 2u : 0u) |
                       (classicJsx ? (*classicJsx ? 12u : 4u) : 0u));
    putText(out, jsxImportSource);
    putText(out, jsxFactory);
    putText(out, jsxFragmentFactory);
    return out;
}

std::string contextFingerprint(const std::filesystem::path& file, const ProjectConfig* config) {
    uint64_t hash = 0xcbf29ce484222325ULL;
    mix(hash, packageType(file));
    // A `browser` map moves the relative imports no edge is recorded for.
    std::filesystem::path manifest;
    std::string package;
    if (packageScope(file, manifest) && readTextFile(manifest, package) &&
        package.find("\"browser\"") != std::string::npos) {
        mix(hash, package);
    }
    if (config) {
        for (const std::string& read : config->filesRead) {
            std::string text;
            readTextFile(read, text);
            mix(hash, read);
            mix(hash, text);
        }
    }
    return std::to_string(hash);
}

std::vector<std::string> listGlobMatches(const std::filesystem::path& dir, const std::string& namePrefix,
                                         const std::string& tail) {
    std::error_code ec;
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        std::error_code kindEc;
        if (!entry.is_regular_file(kindEc) || kindEc) continue;
        const std::string name = entry.path().filename().generic_string();
        if (name.size() <= namePrefix.size() + tail.size()) continue;
        if (name.compare(0, namePrefix.size(), namePrefix) != 0) continue;
        if (name.compare(name.size() - tail.size(), tail.size(), tail) != 0) continue;
        names.push_back(name);
    }
    // Directory order is not defined across filesystems, and the specifier
    // list reaches the output (it is the load order of these modules), so it
    // is sorted rather than taken as read.
    std::sort(names.begin(), names.end());
    return names;
}

std::string packResolutions(const DependencyLog& log) {
    std::string out;
    putNumber(out, log.edges.size());
    for (const auto& e : log.edges) {
        putText(out, e.specifier);
        putText(out, e.importer);
        putText(out, e.target);
        putNumber(out, (e.require ? 1u : 0u) | (e.anyFile ? 2u : 0u));
    }
    putNumber(out, log.contexts.size());
    for (const auto& c : log.contexts) {
        putText(out, c.file);
        putText(out, c.configuration);
        putText(out, c.fingerprint);
    }
    putTexts(out, log.typeFilesRead);
    putTexts(out, log.extraExtensions);
    // Only what resolution reads: the rest of the settings is in the key.
    putText(out, log.settings.tsconfigPath);
    putTexts(out, log.settings.conditions);
    putNumber(out, log.settings.development ? 1 : 0);
    return out;
}

bool unpackResolutions(std::string_view bytes, DependencyLog& log) {
    Reader in{bytes};
    log.edges.resize(in.count());
    for (auto& e : log.edges) {
        e.specifier = in.text();
        e.importer = in.text();
        e.target = in.text();
        const size_t flags = in.number();
        e.require = (flags & 1) != 0;
        e.anyFile = (flags & 2) != 0;
    }
    log.contexts.resize(in.count());
    for (auto& c : log.contexts) {
        c.file = in.text();
        c.configuration = in.text();
        c.fingerprint = in.text();
    }
    log.typeFilesRead = readTexts(in);
    log.extraExtensions = readTexts(in);
    log.settings.tsconfigPath = in.text();
    log.settings.conditions = readTexts(in);
    log.settings.development = in.number() != 0;
    return in.ok && in.rest.empty();
}

bool dependenciesUnchanged(const DependencyLog& log, const std::vector<ModuleRoot>& moduleRoots) {
    for (const auto& glob : log.globs) {
        std::filesystem::path dir;
        const std::filesystem::path importer(glob.importer);
        const bool haveDir = resolveSpecifierDirectory(glob.dirSpecifier, importer, moduleRoots, dir);
        const std::vector<std::string> names =
            haveDir ? listGlobMatches(dir, glob.namePrefix, glob.tail) : std::vector<std::string>{};
        if (names != glob.names) return false;
    }
    ProjectConfigs configs(log.settings.tsconfigPath);
    std::string error;
    for (const auto& context : log.contexts) {
        const std::filesystem::path file(context.file);
        const ProjectConfig* config = configs.forFile(file, error);
        if (!error.empty()) return false;
        if ((config ? config->file.generic_string() : std::string()) != context.configuration) return false;
        if (contextFingerprint(file, config) != context.fingerprint) return false;
    }
    for (const auto& edge : log.edges) {
        // A resolution that now fails is a change as much as one that lands on
        // another file; its diagnostic is the fresh load's to report.
        DiagnosticSink quiet;
        Request request;
        request.specifier = edge.specifier;
        request.importer = std::filesystem::path(edge.importer);
        request.kind = edge.require ? RequestKind::Require : RequestKind::Import;
        request.development = log.settings.development;
        request.conditions = log.settings.conditions;
        request.config = configs.forFile(request.importer, error);
        request.extraExtensions = log.extraExtensions;
        request.anyFile = edge.anyFile;
        std::filesystem::path target;
        const bool found = resolveSpecifier(request, moduleRoots, Span{}, quiet, target);
        if ((found ? target.generic_string() : std::string()) != edge.target) return false;
    }
    return true;
}

}  // namespace bronze::modules
