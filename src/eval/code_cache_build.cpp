// Synchronous compile-only code-cache builder: populates `<key>.bzc` and
// `<key>.mod.<ext>` in `options.codeCacheDir` with the exact same key and
// format as `compileScript`, without running the program.

#include "eval/code_cache.h"
#include "eval/code_cache_internal.h"
#include "eval/eval.h"
#include "eval/eval_internal.h"
#include "eval/native_build.h"

#include <brass/core/leave_behind.hpp>

#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

namespace bronze::eval {

namespace {

namespace fs = std::filesystem;

std::string formatDiagnostics(const DiagnosticSink& diags, const SourceSet& sources) {
    std::string out;
    for (const Diagnostic& d : diags.all()) {
        if (d.severity != Severity::Error) continue;
        if (!out.empty()) out += "; ";
        if (d.span.file < sources.size()) {
            const SourceBuffer& buf = sources.at(d.span.file);
            const auto lc = buf.lineCol(d.span.begin);
            out += std::string(buf.name()) + ":" + std::to_string(lc.line) + ":" + std::to_string(lc.column) + ": ";
        }
        out += d.message;
    }
    return out;
}

bool isConfigOrTypeFile(const std::string& p) {
    const fs::path fp(p);
    const std::string name = fp.filename().string();
    if (name == "tsconfig.json" || name == "jsconfig.json" || name == "package.json") return true;
    const auto endsWith = [&](std::string_view suf) {
        return name.size() >= suf.size() && name.compare(name.size() - suf.size(), suf.size(), suf) == 0;
    };
    return endsWith(".d.ts") || endsWith(".d.mts") || endsWith(".d.cts");
}

std::string u8generic(const fs::path& p) {
    const std::u8string s = p.generic_u8string();
    return std::string(s.begin(), s.end());
}

std::vector<std::string> inferPublishedModules(const std::vector<std::string>& filesRead,
                                               const EvalOptions& options) {
    std::vector<std::string> out;
    if (!options.moduleRegistry || options.classicScript) return out;
    std::unordered_set<std::string> seen;
    std::string entryCanon;
    if (!options.filename.empty()) {
        std::error_code ec;
        const fs::path raw(std::u8string(options.filename.begin(), options.filename.end()));
        const fs::path p = fs::weakly_canonical(raw, ec);
        entryCanon = u8generic(ec ? raw : p);
    }
    for (const std::string& f : filesRead) {
        if (isConfigOrTypeFile(f)) continue;
        if (!options.publishEntry && !entryCanon.empty() && f == entryCanon) continue;
        if (seen.insert(f).second) out.push_back(f);
    }
    if (options.publishEntry && !entryCanon.empty() && seen.insert(entryCanon).second) {
        out.push_back(entryCanon);
    }
    return out;
}

}  // namespace

CodeCacheBuildResult buildCodeCacheEntry(std::string_view source, const EvalOptions& options) {
    CodeCacheBuildResult res;
    if (options.codeCacheDir.empty()) {
        res.errorMessage = "codeCacheDir is empty";
        return res;
    }

    DiagnosticSink diags;
    detail::CompileInputs in;
    if (!detail::gatherInputs(options, in, diags, /*keyOnly=*/false)) {
        SourceSet empty;
        res.errorMessage = formatDiagnostics(diags, empty);
        if (res.errorMessage.empty()) res.errorMessage = "failed to gather compile inputs";
        return res;
    }

    modules::ModuleOptions modOpts = detail::moduleOptionsFor(options);
    const std::optional<cache::Digest> key =
        detail::codeCacheKey(options, modOpts, in, source, /*harvest=*/false);
    if (!key) {
        res.errorMessage = "cannot compute code-cache key (binary identity unavailable)";
        return res;
    }
    res.keyHex = key->hex();
    const std::string resName = "__bronze_eval_res_c" + res.keyHex.substr(0, 16);

    uint64_t bzcChecksum = 0;
    std::vector<std::string> filesRead;
    bool hasValidNative = false;
    std::string why;
    const bool entryValid = cache::detail::inspectEntry(options.codeCacheDir, *key, source, modOpts.moduleRoots,
                                                        modOpts.accessCheck, bzcChecksum, filesRead,
                                                        hasValidNative, why);
    if (entryValid && hasValidNative) {
        res.success = true;
        res.current = true;
        res.filesRead = std::move(filesRead);
        res.publishedModules = inferPublishedModules(res.filesRead, options);
        return res;
    }

    if (!entryValid) {
        SourceSet sources;
        modules::DependencyLog deps;
        modOpts.dependencyLog = &deps;
        auto astModule = modules::loadProgramSource(std::string(source), options.filename, sources, diags, modOpts);
        if (diags.hasErrors() || !astModule) {
            res.errorMessage = formatDiagnostics(diags, sources);
            if (res.errorMessage.empty()) res.errorMessage = "failed to load module graph";
            return res;
        }
        std::unique_ptr<il::Module> ilModule =
            detail::lowerProgram(*astModule, options, in, resName, diags, sources, /*aheadOfTime=*/false);
        astModule.reset();
        if (diags.hasErrors() || !ilModule) {
            res.errorMessage = formatDiagnostics(diags, sources);
            if (res.errorMessage.empty()) res.errorMessage = "failed to lower program to IL";
            return res;
        }
        res.functionCount = ilModule->functions.size();
        res.filesRead = deps.filesRead;
        res.publishedModules = deps.publishedModules;
        cache::store(options.codeCacheDir, options.codeCacheMaxBytes, *key, resName, sources, deps, *ilModule);
        ilModule.reset();
        brass::give_back_freed_memory(/*at_once=*/true);
        if (!cache::detail::readBzcChecksum(cache::detail::entryFile(options.codeCacheDir, *key), *key,
                                            bzcChecksum)) {
            res.errorMessage = "failed to write code-cache entry (.bzc)";
            return res;
        }
    } else {
        res.filesRead = std::move(filesRead);
        res.publishedModules = inferPublishedModules(res.filesRead, options);
        if (options.livesWithFunctions && !hasValidNative) {
            cache::Hit hit;
            std::string loadWhy;
            if (cache::load(options.codeCacheDir, *key, source, modOpts.moduleRoots, /*retainSource=*/false, hit,
                            loadWhy, /*allowNative=*/false, modOpts.accessCheck) &&
                hit.module) {
                res.functionCount = hit.module->functions.size();
            }
        }
    }

    // Mirror eval.cpp's worthBuilding(): a dynamic import() wrapper that only
    // binds already-loaded modules has nothing to build natively.
    if (options.livesWithFunctions && res.functionCount > 0 && res.functionCount <= 1) {
        cache::waitForTrims();
        res.success = true;
        res.skippedNative = true;
        return res;
    }

    if (!cache::nativeCodeCacheEnabled()) {
        cache::waitForTrims();
        res.errorMessage = "native code cache is disabled or unavailable in this build";
        return res;
    }

    cache::detail::NativeBuildJob job;
    job.dir = options.codeCacheDir;
    job.maxBytes = options.codeCacheMaxBytes;
    job.key = *key;
    job.bzcChecksum = bzcChecksum;
    job.resName = resName;
    job.entryText = std::string(source);
    job.functionCount = res.functionCount;
    job.options = options;
    job.options.onProgress = {};
    job.options.externalModulesCaptured = true;
    job.options.moduleHandleOut = nullptr;
    job.inputs = std::move(in);

    std::string buildErr;
    const bool ok = cache::detail::buildNativeModuleHere(job, nullptr, &buildErr);
    brass::give_back_freed_memory(/*at_once=*/true);
    cache::waitForTrims();
    res.success = ok;
    if (!ok) res.errorMessage = buildErr.empty() ? "native module build failed" : std::move(buildErr);
    return res;
}

}  // namespace bronze::eval
