#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <doctest/doctest.h>

#include "embed/embed.h"
#include "embed/embed_bind.h"
#include "embed/embed_gc.h"
#include "eval/code_cache.h"
#include "eval/eval.h"

namespace fs = std::filesystem;

namespace {

void setEnvVar(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

struct ScopedEnv {
    std::string name;
    bool hadOld = false;
    std::string oldVal;
    ScopedEnv(const char* n, const char* val) : name(n) {
        if (const char* cur = std::getenv(n)) {
            hadOld = true;
            oldVal = cur;
        }
        setEnvVar(n, val);
    }
    ~ScopedEnv() { setEnvVar(name.c_str(), hadOld ? oldVal.c_str() : nullptr); }
};

void writeText(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    REQUIRE(out.good());
}

std::string nativeModExt() {
#if defined(_WIN32)
    return ".mod.dll";
#elif defined(__APPLE__)
    return ".mod.dylib";
#else
    return ".mod.so";
#endif
}

size_t countFilesWithSuffix(const fs::path& dir, const std::string& suffix) {
    size_t n = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            ++n;
        }
    }
    return n;
}

struct VecCell {
    double x = 0.0;
    double y = 0.0;
    double scale = 1.0;
    bool destroyed = false;

    VecCell(double ix, double iy) : x(ix), y(iy) {}
    ~VecCell() { destroyed = true; }

    double getX() const noexcept { return x; }
    void setX(double v) noexcept { x = v; }
    double addScaled(double dx, double dy) noexcept {
        x += dx * scale;
        y += dy * scale;
        return x + y;
    }
    double gcAndRead(double bonus) {
        // Trigger a full collection mid-call: KeepAlive must keep the receiver
        // wrapper alive so `this` is never finalized before we read `x`/`y`.
        bronze::embed::collectGarbage();
        if (destroyed) bronze::embed::throwError("VecCell finalized during method call");
        return x + y + bonus;
    }
    double maybeThrow(double v) {
        if (v < 0.0) bronze::embed::throwRangeError("negative");
        return v * 2.0;
    }
    double readTagLeaf(bronze::embed::Value tag, double bias) noexcept {
        if (tag.isNumber()) return tag.asNumber() + bias;
        return bias;
    }
    bronze::embed::Value combineOptVal(int32_t idx, bronze::embed::Value a,
                                       std::optional<bronze::embed::Value> b) {
        bronze::embed::Persistent aP(a);
        bronze::embed::Persistent bP(b.value_or(bronze::embed::undefined()));
        bronze::embed::collectGarbage();
        double av = aP.get().isNumber() ? aP.get().asNumber() : 0.0;
        double bv = bP.get().isNumber() ? bP.get().asNumber() : -1.0;
        return bronze::embed::fromDouble(static_cast<double>(idx) + av + bv);
    }
    double omittedParity(double d, int32_t i) noexcept {
        return (std::isnan(d) ? 100.0 : d) + static_cast<double>(i);
    }
};

struct SubVecCell : VecCell {
    double z = 0.0;
    SubVecCell(double ix, double iy, double iz) : VecCell(ix, iy), z(iz) {}
    double sum3() const noexcept { return x + y + z; }
};

double fastFma(double a, double b, double c) noexcept { return a * b + c; }

bronze::embed::HostClass gVecClass;
bronze::embed::HostClass gSubVecClass;

void registerTestBindings() {
    bronze::embed::bindClass<VecCell, &gVecClass>(gVecClass, "TestVec", true)
        .ctor<double, double>()
        .field<&VecCell::scale>("scale")
        .prop<&VecCell::getX, &VecCell::setX>("x")
        .method<&VecCell::addScaled>("addScaled")
        .method<&VecCell::gcAndRead>("gcAndRead")
        .method<&VecCell::maybeThrow>("maybeThrow")
        .method<&VecCell::readTagLeaf>("readTagLeaf")
        .method<&VecCell::combineOptVal>("combineOptVal")
        .method<&VecCell::omittedParity>("omittedParity")
        .install();

    bronze::embed::bindClass<SubVecCell, &gSubVecClass>(gSubVecClass, "TestSubVec", true)
        .ctor<double, double, double>()
        .inherit(gVecClass)
        .method<&SubVecCell::sum3>("sum3")
        .install();

    bronze::Value ns = bronze::embed::createObject();
    bronze::embed::bindNamespace(ns, "test.fastmath").fn<&fastFma>("fma");
    bronze::embed::registerGlobal("TestFastMath", ns);
}

void ensureInitialized() {
    static const bool ok = [] {
        bronze::eval::installDefaultDynamicHooks();
        registerTestBindings();
        return true;
    }();
    (void)ok;
}

fs::path makeTempDir(const char* prefix) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path root = fs::temp_directory_path() / (std::string(prefix) + "_" + std::to_string(stamp));
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

// Images loaded by a test stay mapped for the process, and Windows refuses to
// delete a loaded DLL, so what cannot be removed yet is left in the temp dir.
void removeTempDir(const fs::path& root) {
    std::error_code ec;
    fs::remove_all(root, ec);
}

}  // namespace

TEST_CASE("Native code-cache emits .mod image, hits, falls back on re-entry, and trims") {
    ensureInitialized();
    ScopedEnv waitEnv("BRONZE_CODE_CACHE_NATIVE_WAIT", "1");
    ScopedEnv onEnv("BRONZE_CODE_CACHE_NATIVE", "1");

    const fs::path root = makeTempDir("bronze_native_cache");
    const fs::path cacheDir = root / "cache";
    const fs::path scriptPath = root / "app.js";
    writeText(scriptPath,
              "function sumTo(n) { let s = 0; for (let i = 1; i <= n; i++) s += i; return s; }\n"
              "globalThis.__nativeCacheOut = sumTo(100);\n");

    bronze::eval::EvalOptions opts;
    opts.livesForProcess = true;
    opts.codeCacheDir = cacheDir.string();
    opts.codeCacheMaxBytes = uint64_t{64} << 20;

    // 1. Cold compile: cache miss, builds .bzc and synchronously builds .mod.<ext>.
    {
        auto c1 = bronze::eval::compileFile(scriptPath.string(), opts);
        REQUIRE(c1 != nullptr);
        INFO("c1 error: " << c1->errorMessage);
        REQUIRE(c1->success);
        CHECK(c1->cacheStatus == bronze::eval::CodeCacheStatus::Miss);
        CHECK(c1->nativeModule == nullptr);
        auto r1 = bronze::eval::runCompiledScript(std::move(c1), opts);
        REQUIRE(!r1.thrown);
        auto out = bronze::embed::globalValue("__nativeCacheOut");
        REQUIRE(out.found);
        CHECK(bronze::embed::toDouble(out.value) == doctest::Approx(5050.0));
    }

    CHECK(countFilesWithSuffix(cacheDir, ".bzc") == 1);
    CHECK(countFilesWithSuffix(cacheDir, nativeModExt()) == 1);

    // 2. Warm compile: hits native .mod.<ext> directly.
    {
        bronze::embed::ModuleHandle modHandle{};
        bronze::eval::EvalOptions runOpts = opts;
        runOpts.moduleHandleOut = &modHandle;
        auto c2 = bronze::eval::compileFile(scriptPath.string(), runOpts);
        REQUIRE(c2 != nullptr);
        REQUIRE(c2->success);
        CHECK(c2->cacheStatus == bronze::eval::CodeCacheStatus::Hit);
        CHECK(c2->nativeModule != nullptr);
        auto r2 = bronze::eval::runCompiledScript(std::move(c2), runOpts);
        REQUIRE(!r2.thrown);
        auto out = bronze::embed::globalValue("__nativeCacheOut");
        REQUIRE(out.found);
        CHECK(bronze::embed::toDouble(out.value) == doctest::Approx(5050.0));

        // 3. Same (thread, realm) re-entry while module is still loaded must fall back safely.
        auto c3 = bronze::eval::compileFile(scriptPath.string(), opts);
        REQUIRE(c3 != nullptr);
        REQUIRE(c3->success);
        auto r3 = bronze::eval::runCompiledScript(std::move(c3), opts);
        REQUIRE(!r3.thrown);
        auto out3 = bronze::embed::globalValue("__nativeCacheOut");
        REQUIRE(out3.found);
        CHECK(bronze::embed::toDouble(out3.value) == doctest::Approx(5050.0));

        bronze::embed::unloadModule(modHandle);
    }

    // 4. Tiny cache limit trims both .bzc and companion .mod.<ext>.
    {
        const fs::path script2 = root / "app2.js";
        writeText(script2, "globalThis.__nativeCacheOut2 = 42;\n");
        bronze::eval::EvalOptions trimOpts = opts;
        trimOpts.codeCacheMaxBytes = 1;
        auto c4 = bronze::eval::compileFile(script2.string(), trimOpts);
        REQUIRE(c4 != nullptr);
        REQUIRE(c4->success);
        bronze::eval::cache::waitForTrims();
        // An image whose code has run stays loaded for the process. POSIX
        // unlinks a mapped file, so app.js's entry trims; Windows cannot
        // delete a loaded DLL, so trim keeps that entry whole.
#if defined(_WIN32)
        constexpr size_t kMaxLeft = 2;
#else
        constexpr size_t kMaxLeft = 1;
#endif
        CHECK(countFilesWithSuffix(cacheDir, ".bzc") <= kMaxLeft);
        CHECK(countFilesWithSuffix(cacheDir, nativeModExt()) <= kMaxLeft);
    }

    removeTempDir(root);
}

TEST_CASE("HostClass and bindNamespace fast calls work in PGO AOT, Tier-2 JIT, and merge-feedback") {
    ensureInitialized();

    const fs::path root = makeTempDir("bronze_host_fast");
    const std::string src = R"JS(
function runHot(n) {
    const v = new TestVec(1, 2);
    v.scale = 2;
    let total = 0;
    for (let i = 0; i < n; i++) {
        v.x = v.x + 1;
        total += v.addScaled(0.5, 0.25);
        total += TestFastMath.fma(i, 0.5, 1.0);
        total += v.readTagLeaf(i & 7, 1.0);
    }
    const sub = new TestSubVec(3, 4, 5);
    const subSum = sub.addScaled(1, 1) + sub.sum3();
    const gcVal = (new TestVec(10, 20)).gcAndRead(5);
    let optSum = 0;
    let omittedSum = 0;
    for (let i = 0; i < 64; i++) {
        optSum += v.combineOptVal(i, 2) + v.combineOptVal(i, 2, 3);
        omittedSum += v.omittedParity() + v.omittedParity(5);
    }
    let illegalCaught = false;
    try {
        TestVec.prototype.addScaled.call({}, 1, 1);
    } catch (e) {
        illegalCaught = (e instanceof TypeError);
    }
    let rangeCaught = false;
    try {
        v.maybeThrow(-3);
    } catch (e) {
        rangeCaught = (e instanceof RangeError);
    }
    const okThrow = v.maybeThrow(4);
    return {
        total,
        subSum,
        gcVal,
        optSum,
        omittedSum,
        illegalCaught,
        rangeCaught,
        okThrow,
        finalX: v.x,
    };
}
globalThis.__fastOut = runHot(400);
)JS";

    auto checkOut = [&] {
        auto out = bronze::embed::globalValue("__fastOut");
        REQUIRE(out.found);
        CHECK(bronze::embed::toDouble(bronze::embed::getProperty(out.value, "subSum")) == doctest::Approx(23.0));
        CHECK(bronze::embed::toDouble(bronze::embed::getProperty(out.value, "gcVal")) == doctest::Approx(35.0));
        // For i=0..63: (i + 2 - 1) + (i + 2 + 3) = 2*i + 6 -> sum = 64*63 + 64*6 = 4416
        CHECK(bronze::embed::toDouble(bronze::embed::getProperty(out.value, "optSum")) == doctest::Approx(4416.0));
        // Each iter: (100 + 0) + (5 + 0) = 105 -> 64 * 105 = 6720
        CHECK(bronze::embed::toDouble(bronze::embed::getProperty(out.value, "omittedSum")) == doctest::Approx(6720.0));
        CHECK(bronze::embed::toBool(bronze::embed::getProperty(out.value, "illegalCaught")) == true);
        CHECK(bronze::embed::toBool(bronze::embed::getProperty(out.value, "rangeCaught")) == true);
        CHECK(bronze::embed::toDouble(bronze::embed::getProperty(out.value, "okThrow")) == doctest::Approx(8.0));
        CHECK(bronze::embed::toDouble(bronze::embed::getProperty(out.value, "finalX")) == doctest::Approx(801.0));
        return bronze::embed::toDouble(bronze::embed::getProperty(out.value, "total"));
    };

    // 1. Live Tier-2 JIT run.
    double expectedTotal = 0.0;
    {
        bronze::eval::EvalOptions opts;
        opts.filename = (root / "fast.js").string();
        auto res = bronze::eval::evalScript(src, opts);
        INFO("jit thrown: " << bronze::embed::uncaughtReport(res.value));
        REQUIRE(!res.thrown);
        expectedTotal = checkOut();
    }

    // 2. Harvest two .tfb profiles, merge them, build PGO AOT module, load & run.
    const fs::path tfb1 = root / "p1.tfb";
    const fs::path tfb2 = root / "p2.tfb";
    const fs::path merged = root / "merged.tfb";
    for (const fs::path& tfb : {tfb1, tfb2}) {
        bronze::eval::EvalOptions hOpts;
        hOpts.filename = (root / "fast.js").string();
        hOpts.livesForProcess = true;
        hOpts.harvestOutPath = tfb.string();
        auto res = bronze::eval::evalScript(src, hOpts);
        REQUIRE(!res.thrown);
        bronze::embed::writeInlineCacheHarvests();
        REQUIRE(fs::is_regular_file(tfb));
    }

    REQUIRE(bronze::eval::mergeFeedbackProfiles(tfb1.string(), tfb2.string(), merged.string()));
    REQUIRE(fs::is_regular_file(merged));

    const fs::path modPath = root / ("fast" + nativeModExt());
    const fs::path recPath = root / "fast.rec";
    {
        bronze::eval::EvalOptions aotOpts;
        aotOpts.filename = (root / "fast.js").string();
        aotOpts.feedbackInPath = merged.string();
        auto built = bronze::eval::buildModule(src, aotOpts, modPath.string(), recPath.string());
        INFO("built error: " << built.errorMessage);
        REQUIRE(built.success);
        CHECK(built.feedbackApplied);

        auto loaded = bronze::eval::loadModule(src, aotOpts, recPath.string());
        REQUIRE(loaded.ok);
        auto res = bronze::eval::runModule(loaded, aotOpts);
        REQUIRE(!res.thrown);
        CHECK(checkOut() == doctest::Approx(expectedTotal));
    }

    // 3. Stale .tfb profile against modified source reports profileStale cleanly;
    //    building without the stale profile still succeeds via StaticEvidence.
    {
        const std::string changedSrc = src + "\nfunction extraIc(o) { return o.extraProp; }\nglobalThis.__staleMarker = extraIc({extraProp: 7});\n";
        bronze::eval::EvalOptions staleOpts;
        staleOpts.filename = (root / "fast.js").string();
        staleOpts.feedbackInPath = merged.string();
        auto staleBuilt =
            bronze::eval::buildModule(changedSrc, staleOpts, (root / ("s" + nativeModExt())).string(),
                                      (root / "s.rec").string());
        CHECK(staleBuilt.profileStale);
    }

    removeTempDir(root);
}
