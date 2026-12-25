// A native module's build job on its way to a process of its own
// (native_build.h), and what the code cache asks before it serves an entry.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "embed/embed.h"
#include "eval/eval.h"
#include "eval/native_build.h"

namespace fs = std::filesystem;
using namespace bronze::eval;

TEST_CASE("a native build job arrives as it was sent") {
    cache::detail::NativeBuildJob job;
    job.dir = "/somewhere/cache";
    job.maxBytes = 77;
    job.key = {3, 4};
    job.bzcChecksum = 5;
    job.resName = "__res";
    job.entryText = std::string("a\0b", 3);
    job.functionCount = 900;
    EvalOptions& o = job.options;
    o.filename = "/app/main.js";
    o.retainSource = false;
    o.moduleRoots = {{"/lib/", fs::path("/srv/lib")}, {"@x/", fs::path("/srv/x")}};
    o.entryResolvesAs = "/app/index.html";
    o.classicScript = true;
    o.classicScriptMarker = "__m";
    o.evalCode = "";
    o.publishTopLevel = true;
    o.emitDebugInfo = true;
    o.moduleRegistry = true;
    o.publishEntry = true;
    o.externalModules = {"/app/a.js"};
    o.extraModuleExtensions = {".bk"};
    o.customModuleLoader = [](const fs::path&) { return bronze::modules::CustomModuleResult{}; };
    o.settings.tsconfigPath = "/app/tsconfig.json";
    o.settings.conditions = {"browser"};
    o.settings.development = true;
    o.settings.commonJsEntry = true;
    o.settings.classicJsx = false;
    o.settings.jsxImportSource = "p";
    o.settings.jsxFactory = "h";
    o.settings.jsxFragmentFactory = "F";
    job.inputs.hostGlobals = {"bro", "document"};
    job.inputs.feedbackText = "t";

    const std::string bytes = cache::detail::packNativeBuildJob(job);
    cache::detail::NativeBuildJob got;
    REQUIRE(cache::detail::unpackNativeBuildJob(bytes, got));
    CHECK(cache::detail::packNativeBuildJob(got) == bytes);
    // The key is what the building process trusts it by.
    const auto keyOf = [](const cache::detail::NativeBuildJob& j) {
        return detail::programKey("p", j.options, detail::moduleOptionsFor(j.options), j.inputs, j.entryText).hex();
    };
    CHECK(keyOf(got) == keyOf(job));
    CHECK(got.options.externalModulesCaptured);
    REQUIRE(got.options.settings.classicJsx.has_value());
    CHECK_FALSE(*got.options.settings.classicJsx);

    CHECK_FALSE(cache::detail::unpackNativeBuildJob(std::string_view(bytes).substr(0, bytes.size() - 1), got));
    CHECK_FALSE(cache::detail::unpackNativeBuildJob(bytes + "x", got));
}

TEST_CASE("a cached program is not served once the host refuses a file it was built from") {
    installDefaultDynamicHooks();
    const fs::path root = fs::temp_directory_path() / "bronze_cache_refused";
    fs::remove_all(root);
    fs::create_directories(root / "app");
    fs::create_directories(root / "other");
    std::ofstream(root / "app" / "main.js") << "import { v } from '../other/v.js';\nglobalThis.__refusedOut = v;\n";
    std::ofstream(root / "other" / "v.js") << "export const v = 41 + 1;\n";

    bool allowed = true;
    EvalOptions opts;
    opts.livesForProcess = true;
    opts.codeCacheDir = (root / "cache").string();
    opts.moduleAccessCheck = [&](const fs::path& p) -> std::string {
        return !allowed && p.filename() == "v.js" ? "not allowed" : "";
    };
    const std::string main = (root / "app" / "main.js").string();
    const auto first = compileFile(main, opts);
    REQUIRE(first->success);
    CHECK(first->cacheStatus == CodeCacheStatus::Miss);
    const auto second = compileFile(main, opts);
    REQUIRE(second->success);
    CHECK(second->cacheStatus == CodeCacheStatus::Hit);
    allowed = false;
    const auto third = compileFile(main, opts);
    CHECK(third->cacheStatus != CodeCacheStatus::Hit);
    CHECK_FALSE(third->success);
    stopBackgroundCompiles();
    std::error_code ec;
    fs::remove_all(root, ec);
}
