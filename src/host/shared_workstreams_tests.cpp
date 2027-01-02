#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "embed/embed.h"
#include "embed/embed_bind.h"
#include "embed/embed_gc.h"
#include "embed/embed_options.h"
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
    double sumF32(bronze::embed::Float32List vals, double offset, double len) noexcept {
        if (!vals) return -1.0;
        size_t off = !std::isnan(offset) && offset > 0.0 ? static_cast<size_t>(offset) : 0;
        if (off > vals.count) off = vals.count;
        size_t cnt = vals.count - off;
        if (!std::isnan(len)) {
            size_t l = len > 0.0 ? static_cast<size_t>(len) : 0;
            if (l > 0 && l < cnt) cnt = l;
        }
        double s = 0.0;
        for (size_t i = 0; i < cnt; ++i) s += static_cast<double>(vals.data[off + i]);
        return s;
    }
    double sumI32(bronze::embed::Int32List vals) noexcept {
        if (!vals) return -1.0;
        double s = 0.0;
        for (size_t i = 0; i < vals.count; ++i) s += static_cast<double>(vals.data[i]);
        return s;
    }
    double sumU32(bronze::embed::Uint32List vals) noexcept {
        if (!vals) return -1.0;
        double s = 0.0;
        for (size_t i = 0; i < vals.count; ++i) s += static_cast<double>(vals.data[i]);
        return s;
    }
    double sumBufBytes(bronze::embed::BufferView view, double srcOffset, double length) noexcept {
        if (!view) return -1.0;
        const size_t elemCount = view.byteLength / view.bytesPerElement;
        size_t off = !std::isnan(srcOffset) && srcOffset > 0.0 ? static_cast<size_t>(srcOffset) : 0;
        if (off > elemCount) off = elemCount;
        size_t cnt = elemCount - off;
        if (!std::isnan(length)) {
            size_t l = length >= 0.0 ? static_cast<size_t>(length) : 0;
            if (l < cnt) cnt = l;
        }
        const size_t byteStart = off * view.bytesPerElement;
        const size_t byteCount = cnt * view.bytesPerElement;
        double s = 0.0;
        for (size_t i = 0; i < byteCount; ++i) s += static_cast<double>(view.data[byteStart + i]);
        return s;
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
        .method<&VecCell::sumF32>("sumF32", 1)
        .method<&VecCell::sumI32>("sumI32")
        .method<&VecCell::sumU32>("sumU32")
        .method<&VecCell::sumBufBytes>("sumBufBytes", 1)
        .install();

    bronze::embed::bindClass<SubVecCell, &gSubVecClass>(gSubVecClass, "TestSubVec", true)
        .ctor<double, double, double>()
        .inherit(gVecClass)
        .method<&SubVecCell::sum3>("sum3")
        .install();

    bronze::Value ns = bronze::embed::createObject();
    bronze::embed::bindNamespace(ns, "test.fastmath")
        .fn<&fastFma>("fma")
        .rawFn("detach", 1, [](bronze::Value, std::span<const bronze::Value> a) -> bronze::Value {
            if (!a.empty()) bronze::embed::detachArrayBuffer(a[0]);
            return bronze::embed::undefined();
        });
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

TEST_CASE("buildCodeCacheEntry builds .bzc and .mod that compileScript hits via codeCacheBrought") {
    ensureInitialized();
    const fs::path root = makeTempDir("bronze_offline_code_cache_");
    const fs::path appDir = root / "app";
    const fs::path broughtDir = root / "brought";
    const fs::path emptyCache = root / "empty_cache";
    fs::create_directories(appDir);
    fs::create_directories(broughtDir);
    fs::create_directories(emptyCache);
    std::ofstream(appDir / "dep.js") << "export function add(a, b) { return a + b; }\n";
    const std::string src = "import { add } from './dep.js';\nglobalThis.__offlineSum = add(19, 23);\n";
    const fs::path entry = appDir / "main.js";
    std::ofstream(entry) << src;

    bronze::eval::EvalOptions opts;
    opts.filename = entry.string();
    opts.entryResolvesAs = entry;
    opts.moduleRegistry = true;
    opts.publishEntry = true;
    opts.livesForProcess = true;
    opts.retainSource = true;
    opts.codeCacheDir = broughtDir.string();
    opts.codeCacheMaxBytes = UINT64_MAX;
    opts.externalModulesCaptured = true;
    opts.buildThreads = 2;

    const auto built = bronze::eval::buildCodeCacheEntry(src, opts);
    REQUIRE_MESSAGE(built.success, built.errorMessage);
    CHECK_FALSE(built.current);
    CHECK(countFilesWithSuffix(broughtDir, ".bzc") == 1);
    CHECK(countFilesWithSuffix(broughtDir, nativeModExt()) == 1);

    const auto again = bronze::eval::buildCodeCacheEntry(src, opts);
    REQUIRE_MESSAGE(again.success, again.errorMessage);
    CHECK(again.current);
    CHECK(again.keyHex == built.keyHex);

    bronze::eval::EvalOptions runOpts = opts;
    runOpts.codeCacheDir = emptyCache.string();
    runOpts.codeCacheBrought = broughtDir.string();
    auto hit = bronze::eval::compileScript(src, runOpts);
    REQUIRE(hit != nullptr);
    REQUIRE(hit->success);
    CHECK(hit->cacheStatus == bronze::eval::CodeCacheStatus::Hit);
    CHECK(hit->cacheNote == "came with the program");
    CHECK(hit->nativeModule != nullptr);
    const auto res = bronze::eval::runCompiledScript(std::move(hit), runOpts);
    CHECK_FALSE(res.thrown);
    CHECK(bronze::embed::toDouble(bronze::embed::globalValue("__offlineSum").value) == 42.0);

    removeTempDir(root);
}

TEST_CASE("freedWithThreads: a shared program goes with the last thread that runs it, and a buffer with its thread") {
    ensureInitialized();
    bronze::eval::EvalOptions opts;
    opts.shareAcrossThreads = true;
    const std::string src = "let n = 0; globalThis.bump = () => ++n; for (let i = 0; i < 50; i++) bump(); globalThis.out = bump();\n";
    static std::atomic<int> freed{0};
    freed = 0;
    // One run of `src` on a thread of its own, which holds it until `end`.
    struct Run {
        std::promise<std::weak_ptr<bronze::BrassTieredProgram>> ran;
        std::promise<void> end;
        std::thread thread;
    };
    auto begin = [&](Run& run) {
        run.thread = std::thread([&] {
            auto c = bronze::eval::compileScript(src, opts);
            std::weak_ptr<bronze::BrassTieredProgram> program = c->program;
            const bool ok = !bronze::eval::runCompiledScript(std::move(c), opts).thrown &&
                            bronze::embed::toDouble(bronze::embed::globalValue("out").value) == 51;
            bronze::embed::Persistent held(bronze::embed::createExternalArrayBuffer(
                static_cast<uint8_t*>(std::malloc(64)), 64, [](void*, uint8_t* bytes) { std::free(bytes); ++freed; }, nullptr));
            run.ran.set_value(ok ? program : std::weak_ptr<bronze::BrassTieredProgram>{});
            run.end.get_future().wait();
            bronze::eval::endThreadPrograms();
        });
        return run.ran.get_future().get();
    };
    auto end = [](Run& run) { run.end.set_value(); run.thread.join(); };
    for (const bool freedWith : {true, false}) {
        INFO("freedWithThreads " << freedWith);
        opts.freedWithThreads = freedWith;
        opts.filename = freedWith ? "made-up.js" : "file.js";
        Run a, b, c;
        auto first = begin(a), second = begin(b);
        REQUIRE(!first.expired());
        CHECK(first.lock() == second.lock());
        end(a);  // the home of its module data, before the other
        CHECK(!second.expired());
        end(b);
        CHECK(second.expired() == freedWith);
        auto third = begin(c);
        CHECK(!third.expired());
        end(c);
        CHECK(third.expired() == freedWith);
    }
    CHECK(freed == 6);
}

TEST_CASE("a program held a moment longer than the thread that ran it is on none of that thread's heap") {
    ensureInitialized();
    // As a quitting host holds each one while it stops its compiles. The
    // function may outlive the run, so the thread keeps the program.
    for (int i = 0; i < 8; ++i) {
        std::shared_ptr<bronze::BrassTieredProgram> held;
        bool ok = false;
        std::thread([&] {
            bronze::eval::EvalOptions opts;
            auto c = bronze::eval::compileScript("globalThis.f = () => 7; globalThis.out = f();", opts);
            held = c->program;
            ok = !bronze::eval::runCompiledScript(std::move(c), opts).thrown &&
                 bronze::embed::toDouble(bronze::embed::globalValue("out").value) == 7;
            bronze::eval::endThreadPrograms();
        }).join();
        CHECK(ok);
        CHECK(held.use_count() == 1);
        held.reset();
    }
}

TEST_CASE("atCheckpoint: one call after the next drain, and one it asks for itself the drain after") {
    int calls = 0;
    bronze::embed::drainMicrotasks();
    CHECK_FALSE(bronze::embed::microtasksPending());
    bronze::embed::atCheckpoint([](void* p) {
        if (++*static_cast<int*>(p) == 1)
            bronze::embed::atCheckpoint([](void* q) { *static_cast<int*>(q) += 10; }, p);
    }, &calls);
    CHECK(calls == 0);
    CHECK(bronze::embed::microtasksPending());
    bronze::embed::drainMicrotasks();
    CHECK(calls == 1);
    bronze::embed::drainMicrotasks();
    CHECK(calls == 11);
    bronze::embed::drainMicrotasks();
    CHECK(calls == 11);
}

TEST_CASE("atCheckpoint: per-stack inside a compartment fiber") {
    ensureInitialized();
    namespace ev = bronze::embed;
    ev::Realm* realm = ev::createRealm();
    ev::CompartmentOptions opts;
    opts.sliceMs = 0.5;
    opts.name = "ckpt-test";
    ev::Compartment* comp = ev::createCompartment(realm, opts);
    struct State {
        int calls = 0;
        bool onFiber = false;
        bool stop = false;
        ev::Compartment* comp = nullptr;
    } st;
    st.comp = comp;
    {
        ev::RealmScope scope(realm);
        auto cb = [](void* p) {
            auto* s = static_cast<State*>(p);
            ++s->calls;
            s->onFiber = (ev::runningCompartment() == s->comp);
        };
        ev::registerGlobal("__should_stop", ev::makeFunction([&st](bronze::Value, std::span<const bronze::Value>) -> bronze::Value {
            return bronze::Value::fromBool(st.stop);
        }));
        ev::registerGlobal("__queue_ckpt", ev::makeFunction([&st, cb](bronze::Value, std::span<const bronze::Value>) -> bronze::Value {
            // Queue the same (fn, data) twice to verify per-stack dedup.
            ev::atCheckpoint(cb, &st);
            ev::atCheckpoint(cb, &st);
            return ev::undefined();
        }));
        const auto compiled = bronze::eval::evalScript(
            "globalThis.__spin = function() { __queue_ckpt(); __queue_ckpt(); while (!__should_stop()) {} };");
        REQUIRE_FALSE(compiled.thrown);
        ev::Persistent spinFn(ev::globalValue("__spin").value);
        REQUIRE(ev::isFunction(spinFn.get()));

        ev::CompartmentStatus status = ev::runInCompartment(comp, [&] {
            const auto r = ev::call(spinFn.get(), ev::undefined(), {});
            CHECK_FALSE(r.thrown);
        });
        REQUIRE(status.state == ev::CompartmentState::Yielded);
        CHECK(st.calls == 0);
        CHECK_FALSE(ev::microtasksPending());

        int hostCalls = 0;
        ev::atCheckpoint([](void* p) { ++*static_cast<int*>(p); }, &hostCalls);
        ev::drainMicrotasks();
        CHECK(hostCalls == 1);
        CHECK(st.calls == 0);

        st.stop = true;
        for (int tries = 0; tries < 200 && status.state == ev::CompartmentState::Yielded; ++tries) {
            status = ev::resumeCompartment(comp);
        }
        CHECK(status.state == ev::CompartmentState::Idle);
        CHECK(st.calls == 1);
        CHECK(st.onFiber);
    }
    ev::destroyCompartment(comp);
    ev::destroyRealm(realm);
}

TEST_CASE("Options: a key the function does not take, and one it does not declare, are named") {
    ensureInitialized();
    namespace ev = bronze::embed;
    ev::registerGlobal("takesOptions", ev::makeFunction([](bronze::Value, std::span<const bronze::Value> a) -> bronze::Value {
        const ev::Options o(a.empty() ? ev::undefined() : a[0], "takesOptions", {"lr", "steps", "name"});
        if (o.flag("steps", false)) o.number("undeclared", 0);
        return ev::fromUtf8(std::to_string(static_cast<int>(o.number("lr", 7))) + o.string("name", "-"));
    }));
    // Each expression's value, or the message it threw.
    auto run = [](const std::string& expr) {
        const auto r = bronze::eval::evalScript("globalThis.optOut = (() => { try { return String(" + expr +
                                                "); } catch (e) { return e.name + ': ' + e.message; } })();");
        REQUIRE(!r.thrown);
        return ev::toUtf8(ev::globalValue("optOut").value);
    };
    CHECK(run("takesOptions()") == "7-");
    CHECK(run("takesOptions(null)") == "7-");
    CHECK(run("takesOptions({ lr: 3, name: 'n' })") == "3n");
    CHECK(run("takesOptions({ lr: 3, stepz: 1 })") == "TypeError: takesOptions: no option 'stepz' (it takes lr, steps, name)");
    CHECK(run("takesOptions({ steps: true })") == "Error: takesOptions: reads option 'undeclared' without declaring it");
    // A dictionary's keys are its own, not its shape's.
    CHECK(run("(() => { const o = {}; for (let i = 0; i < 3000; i++) o['k' + i] = i; for (let i = 0; i < 3000; i++) delete o['k' + i]; "
              "o.lr = 5; const ok = takesOptions(o); o.lrr = 1; try { takesOptions(o); } catch (e) { return ok + e.message.slice(0, 32); } })()") ==
          "5-takesOptions: no option 'lrr' (i");
    // What is inherited, or not enumerable, was not passed as an option.
    CHECK(run("takesOptions(Object.create({ other: 1, lr: 4 }))") == "4-");
    CHECK(run("takesOptions(Object.defineProperty({}, 'hidden', { value: 1 }))") == "7-");
    // Not option bags.
    CHECK(run("takesOptions([1, 2])") == "7-");
    CHECK(run("takesOptions(new Float32Array(2))") == "7-");
    CHECK(run("takesOptions(new TestVec(1, 2))") == "7-");
}

TEST_CASE("nativeOnceReused: a unit has its native module from its second time on") {
    ensureInitialized();
    ScopedEnv waitEnv("BRONZE_CODE_CACHE_NATIVE_WAIT", "1");
    ScopedEnv onEnv("BRONZE_CODE_CACHE_NATIVE", "1");
    const fs::path root = makeTempDir("bronze_native_reused");
    const fs::path cacheDir = root / "cache";
    bronze::eval::EvalOptions opts;
    opts.livesForProcess = true;
    opts.nativeOnceReused = true;
    opts.codeCacheDir = cacheDir.string();
    const std::string src = "globalThis.__nativeReusedOut = (globalThis.__nativeReusedOut || 0) + 1;\n";
    for (int time = 1; time <= 3; ++time) {
        INFO("time " << time);
        auto c = bronze::eval::compileScript(src, opts);
        REQUIRE(c != nullptr);
        REQUIRE(c->success);
        CHECK((c->cacheStatus == bronze::eval::CodeCacheStatus::Hit) == (time > 1));
        CHECK((c->nativeModule != nullptr) == (time > 2));
        CHECK(countFilesWithSuffix(cacheDir, nativeModExt()) == (time > 1 ? 1u : 0u));
        REQUIRE(!bronze::eval::runCompiledScript(std::move(c), opts).thrown);
        CHECK(bronze::embed::toDouble(bronze::embed::globalValue("__nativeReusedOut").value) == doctest::Approx(time));
    }
    removeTempDir(root);
}

TEST_CASE("a native module's build that is stopped goes on from its optimized program") {
    ensureInitialized();
    const fs::path root = makeTempDir("bronze_native_resumed");
    const fs::path cacheDir = root / "cache";
    ScopedEnv onEnv("BRONZE_CODE_CACHE_NATIVE", "1");
    ScopedEnv delayEnv("BRONZE_CODE_CACHE_NATIVE_DELAY_MS", "0");
    ScopedEnv fnCacheEnv("BRONZE_FN_CACHE_DIR", (root / "fn").string().c_str());
    std::string src = "let total = 0;\n";
    for (int i = 0; i < 400; ++i) {
        const std::string n = std::to_string(i);
        src += "function f" + n + "(a, o) { let s = " + n + "; for (let i = 0; i < a.length; i++) { const v = a[i];"
               " if (v > o.min && v < o.max) s += v * o.scale; else if (o.skip) continue; else s -= o.min; }"
               " return s + a.map((x) => x + " + n + ").filter((x) => x % 2).length; }\n"
               "total += f" + n + "([1, 2, 3], { min: 0, max: 9, scale: 2, skip: false });\n";
    }
    src += "globalThis.__nativeResumedOut = total;\n";
    double want = 0;
    for (int i = 0; i < 400; ++i) want += i + 12 + (i % 2 == 0 ? 2 : 1);

    bronze::eval::EvalOptions opts;
    opts.livesForProcess = true;
    opts.codeCacheDir = cacheDir.string();
    const auto run = [&](bool native) {
        auto c = bronze::eval::compileScript(src, opts);
        REQUIRE(c != nullptr);
        REQUIRE(c->success);
        CHECK((c->nativeModule != nullptr) == native);
        REQUIRE(!bronze::eval::runCompiledScript(std::move(c), opts).thrown);
        CHECK(bronze::embed::toDouble(bronze::embed::globalValue("__nativeResumedOut").value) == doctest::Approx(want));
    };
    run(false);
    // The app is closed as soon as the program is optimized.
    const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(2);
    while (countFilesWithSuffix(cacheDir, ".bzo") == 0 && countFilesWithSuffix(cacheDir, nativeModExt()) == 0 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    bronze::eval::cache::stopNativeModuleBuilds();
    CHECK(countFilesWithSuffix(cacheDir, ".bzo") == 1);
    CHECK(countFilesWithSuffix(cacheDir, nativeModExt()) == 0);
    // The next time is no other program, and its build ends.
    run(false);
    bronze::eval::cache::stopNativeModuleBuilds(/*drainQueue=*/true);
    CHECK(countFilesWithSuffix(cacheDir, nativeModExt()) == 1);
    CHECK(countFilesWithSuffix(cacheDir, ".bzo") == 0);
    run(true);
    removeTempDir(root);
}

TEST_CASE("TypedArray and BufferView fast calls work in Tier-2 JIT and PGO AOT with fallback") {
    ensureInitialized();

    const fs::path root = makeTempDir("bronze_ta_fast");
    const std::string src = R"JS(
function runTypedArrayFast(n) {
    const v = new TestVec(0, 0);
    const f32 = new Float32Array([1.5, 2.5, 3.5, 4.5, 5.5, 6.5]);
    const f32Sub = f32.subarray(2, 5); // [3.5, 4.5, 5.5] -> sum 13.5
    const i32 = new Int32Array([-10, 20, -30, 40]); // sum 20
    const u32 = new Uint32Array([1, 2, 3, 4]); // sum 10
    const u8 = new Uint8Array([10, 20, 30, 40, 50]); // sum 150
    const ab = new ArrayBuffer(4);
    const abView = new Uint8Array(ab);
    abView[0] = 1; abView[1] = 2; abView[2] = 3; abView[3] = 4;
    const f64 = new Float64Array([1.0, 2.0, 3.0, 4.0]);
    const plain = [1, 2, 3, 4];

    let f32Fast = 0;
    let f32SubFast = 0;
    let i32Fast = 0;
    let u32Fast = 0;
    let bufFast = 0;
    let polySum = 0;
    for (let i = 0; i < n; i++) {
        f32Fast += v.sumF32(f32);
        f32SubFast += v.sumF32(f32Sub, 1, 2); // 4.5 + 5.5 = 10
        i32Fast += v.sumI32(i32);
        u32Fast += v.sumU32(u32);
        bufFast += v.sumBufBytes(u8, 1, 3); // 20 + 30 + 40 = 90
        polySum += v.sumF32((i & 1) === 0 ? f32 : plain);
    }

    const plainF32 = v.sumF32(plain);
    const f64F32 = v.sumF32(f64);
    const plainI32 = v.sumI32([-5, 15, -2]);
    const plainU32 = v.sumU32([1, 2, 3]);
    const abBuf = v.sumBufBytes(ab);
    const zeroLenBuf = v.sumBufBytes(u8, 1, 0);
    const omittedF32 = v.sumF32();
    const nullF32 = v.sumF32(null);
    const emptyF32 = v.sumF32(new Float32Array(0));

    const det = new Float32Array([7, 8, 9]);
    TestFastMath.detach(det);
    const detachedF32 = v.sumF32(det);
    const detachedBuf = v.sumBufBytes(det);

    return {
        f32Fast,
        f32SubFast,
        i32Fast,
        u32Fast,
        bufFast,
        polySum,
        plainF32,
        f64F32,
        plainI32,
        plainU32,
        abBuf,
        zeroLenBuf,
        omittedF32,
        nullF32,
        emptyF32,
        detachedF32,
        detachedBuf,
        f32Len: TestVec.prototype.sumF32.length,
        bufLen: TestVec.prototype.sumBufBytes.length,
    };
}
globalThis.__taFastOut = runTypedArrayFast(3000);
)JS";

    auto checkOut = [&] {
        auto out = bronze::embed::globalValue("__taFastOut");
        REQUIRE(out.found);
        auto num = [&](const char* k) {
            return bronze::embed::toDouble(bronze::embed::getProperty(out.value, k));
        };
        CHECK(num("f32Fast") == doctest::Approx(3000.0 * 24.0));
        CHECK(num("f32SubFast") == doctest::Approx(3000.0 * 10.0));
        CHECK(num("i32Fast") == doctest::Approx(3000.0 * 20.0));
        CHECK(num("u32Fast") == doctest::Approx(3000.0 * 10.0));
        CHECK(num("bufFast") == doctest::Approx(3000.0 * 90.0));
        CHECK(num("polySum") == doctest::Approx(1500.0 * 24.0 + 1500.0 * 10.0));
        CHECK(num("plainF32") == doctest::Approx(10.0));
        CHECK(num("f64F32") == doctest::Approx(10.0));
        CHECK(num("plainI32") == doctest::Approx(8.0));
        CHECK(num("plainU32") == doctest::Approx(6.0));
        CHECK(num("abBuf") == doctest::Approx(10.0));
        CHECK(num("zeroLenBuf") == doctest::Approx(0.0));
        CHECK(num("omittedF32") == doctest::Approx(-1.0));
        CHECK(num("nullF32") == doctest::Approx(-1.0));
        CHECK(num("emptyF32") == doctest::Approx(0.0));
        CHECK(num("detachedF32") == doctest::Approx(-1.0));
        CHECK(num("detachedBuf") == doctest::Approx(-1.0));
        CHECK(num("f32Len") == doctest::Approx(1.0));
        CHECK(num("bufLen") == doctest::Approx(1.0));
    };

    // 1. Live Tier-2 JIT run.
    {
        bronze::eval::EvalOptions opts;
        opts.filename = (root / "ta_fast.js").string();
        auto res = bronze::eval::evalScript(src, opts);
        INFO("jit thrown: " << bronze::embed::uncaughtReport(res.value));
        REQUIRE(!res.thrown);
        checkOut();
    }

    // 2. Harvest .tfb, build PGO AOT module, load & run.
    const fs::path tfb = root / "ta.tfb";
    {
        bronze::eval::EvalOptions hOpts;
        hOpts.filename = (root / "ta_fast.js").string();
        hOpts.livesForProcess = true;
        hOpts.harvestOutPath = tfb.string();
        auto res = bronze::eval::evalScript(src, hOpts);
        REQUIRE(!res.thrown);
        bronze::embed::writeInlineCacheHarvests();
        REQUIRE(fs::is_regular_file(tfb));
    }

    const fs::path modPath = root / ("ta_fast" + nativeModExt());
    const fs::path recPath = root / "ta_fast.rec";
    {
        bronze::eval::EvalOptions aotOpts;
        aotOpts.filename = (root / "ta_fast.js").string();
        aotOpts.feedbackInPath = tfb.string();
        auto built = bronze::eval::buildModule(src, aotOpts, modPath.string(), recPath.string());
        INFO("built error: " << built.errorMessage);
        REQUIRE(built.success);
        CHECK(built.feedbackApplied);

        auto loaded = bronze::eval::loadModule(src, aotOpts, recPath.string());
        REQUIRE(loaded.ok);
        auto res = bronze::eval::runModule(loaded, aotOpts);
        REQUIRE(!res.thrown);
        checkOut();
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
