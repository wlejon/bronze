#include "runtime/realm.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/builtin_object.h"
#include "runtime/host_globals.h"
#include "runtime/lockdown.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/selfhost_objects.h"
#include "runtime/shape.h"
#include "runtime/stack_locals.h"
#include "runtime/string.h"
#include "runtime/module_instance.h"
#include "runtime/tls_block.h"
#include "runtime/wasm_hooks.h"

namespace bronze {

static const std::thread::id g_realmMainThreadId = std::this_thread::get_id();
static thread_local bool g_realmTlsGone = false;
static thread_local Realm* g_defaultRealm = nullptr;
// The realm whose module instances activateTopRealm last made active.
static thread_local const Realm* g_activeRealm = nullptr;

// Realm slots on this thread: index = slot, the realm while it lives, null
// once destroyed (a slot is never handed out twice, so a function or handle
// of a destroyed realm can never be taken for a later realm's). Slot 0 is
// "no realm".
struct RealmTls {
    std::vector<Realm*> realmStack;
    std::vector<Realm*> liveRealms;
    std::vector<Realm*> slotRealms;

    ~RealmTls() {
        if (std::this_thread::get_id() != g_realmMainThreadId) {
            rtTeardownThreadRealms();
        }
        g_realmTlsGone = true;
    }
};
static thread_local RealmTls g_realmTls;

static void assignSlot(Realm* r) {
    if (g_realmTls.slotRealms.empty()) g_realmTls.slotRealms.push_back(nullptr);
    if (g_realmTls.slotRealms.size() > kMaxRealmSlot) {
        fatal("realm: more realms were made on this thread than a slot can name");
    }
    r->setSlot(static_cast<uint32_t>(g_realmTls.slotRealms.size()));
    g_realmTls.slotRealms.push_back(r);
}

// The TLS block's copy of rtCurrentRealmSlot (bronze_abi_tls.h, realm_slot),
// which a call from compiled code compares a callee's realm against before it
// enters the callee's code itself. Written wherever the answer can change: the
// realm stack's top (activateTopRealm, which every push, pop, destroy and
// stack switch that moves the top goes through), the default realm's creation,
// and the thread's teardown. A stale copy that matched a callee's slot would
// run that callee outside its realm, which is why there is no other writer.
static thread_local uint32_t t_realmless = 0;

static uint32_t currentRealmSlotOf() noexcept {
    if (t_realmless != 0) return 0;
    if (!g_realmTlsGone && !g_realmTls.realmStack.empty()) return g_realmTls.realmStack.back()->slot();
    return g_defaultRealm ? g_defaultRealm->slot() : 0;
}

static void syncTlsRealmSlot() noexcept { runtime::rtTls()->realm_slot = currentRealmSlotOf(); }

// Generated code addresses a module's writable tables through the TLS
// block's delta array, which is the CURRENT realm's: each realm has its own
// instance of every module entered in it (module_instance.cpp). The default
// realm keeps the thread's own table (realm slot 0 there).
static void activateTopRealm() {
    Realm* top = (!g_realmTlsGone && !g_realmTls.realmStack.empty()) ? g_realmTls.realmStack.back() : g_defaultRealm;
    g_activeRealm = top;
    runtime::rtActivateRealmModuleInstances(top && top != g_defaultRealm ? top->slot() : 0);
    syncTlsRealmSlot();
}

// The realm stack is per STACK (runtime/stack_locals.h): a compartment's fiber
// enters its own realm, and the stack it switches to finds its own realm on
// top again, with that realm's module instances active and the global caches
// (which name one realm's globals) dropped.
static const int g_realmStackLocal = [] {  // NOLINT: registered for its effect
    brass::gc::StackLocal local;
    local.save = [](void** slot) {
        auto* box = static_cast<std::vector<Realm*>*>(*slot);
        if (box == nullptr) {
            box = new std::vector<Realm*>();
            *slot = box;
        }
        if (!g_realmTlsGone) box->swap(g_realmTls.realmStack);
    };
    local.restore = [](void** slot, bool fresh) {
        if (g_realmTlsGone) return;
        auto* box = static_cast<std::vector<Realm*>*>(*slot);
        if (fresh || box == nullptr) {
            g_realmTls.realmStack.clear();
        } else {
            box->swap(g_realmTls.realmStack);
        }
        // Only a change of the active realm costs anything: a switch between
        // stacks running the same realm (or none) keeps its caches.
        const Realm* top = g_realmTls.realmStack.empty() ? g_defaultRealm : g_realmTls.realmStack.back();
        if (top != g_activeRealm) {
            const uint32_t prevSlot = g_activeRealm ? g_activeRealm->slot() : 0;
            activateTopRealm();
            runtime::rtInvalidateGlobalCaches();
            if (currentRealmSlotOf() != prevSlot) runtime::rtInvalidateModuleFnSlots();
        }
        syncTlsRealmSlot();
    };
    local.release = [](void* value) { delete static_cast<std::vector<Realm*>*>(value); };
    return brass::gc::register_stack_local(local);
}();

RealmlessScope::RealmlessScope() noexcept {
    ++t_realmless;
    syncTlsRealmSlot();
}

RealmlessScope::~RealmlessScope() {
    --t_realmless;
    syncTlsRealmSlot();
}

uint32_t rtCurrentRealmSlot() noexcept { return currentRealmSlotOf(); }

CalleeRealmScope::CalleeRealmScope(uint32_t slot) {
    if (slot == 0 || slot == rtCurrentRealmSlot()) return;
    Realm* r = rtRealmForSlot(slot);
    if (!r) {
        dead_ = rtRealmSlotDestroyed(slot);
        return;
    }
    rtEnterRealm(r);
    entered_ = true;
}

CalleeRealmScope::~CalleeRealmScope() {
    if (entered_) rtExitRealm();
}

bool rtRealmSlotInCurrentGroup(uint32_t slot) noexcept {
    if (slot == 0) return true;
    if (g_realmTlsGone) return false;
    const Realm* current = !g_realmTls.realmStack.empty() ? g_realmTls.realmStack.back() : g_defaultRealm;
    if (!current) return false;
    if (slot == current->slot()) return true;
    const Realm* owner = rtRealmForSlot(slot);
    return owner != nullptr && owner->group() == current->group();
}

Realm* rtRealmForSlot(uint32_t slot) noexcept {
    if (g_realmTlsGone || slot == 0 || slot >= g_realmTls.slotRealms.size()) return nullptr;
    return g_realmTls.slotRealms[slot];
}

bool rtRealmSlotDestroyed(uint32_t slot) noexcept {
    return !g_realmTlsGone && slot != 0 && slot < g_realmTls.slotRealms.size() && g_realmTls.slotRealms[slot] == nullptr;
}

static const char* const kGlobalObjectNames[] = {
    "Math", "Object", "Number", "JSON", "Array", "String", "Boolean", "Symbol", "BigInt", "RegExp",
    "Promise", "Map", "Set", "WeakMap", "WeakSet", "Error", "TypeError", "AggregateError",
    "RangeError", "SyntaxError", "ReferenceError", "URIError", "EvalError", "isNaN", "isFinite", "parseInt",
    "parseFloat", "ArrayBuffer", "Int8Array", "Uint8Array", "Uint8ClampedArray", "Int16Array",
    "Uint16Array", "Int32Array", "Uint32Array", "Float32Array", "Float64Array", "DataView",
    "Float16Array", "BigInt64Array", "BigUint64Array", "SharedArrayBuffer", "Atomics",
    "Function", "Proxy", "Reflect", "Date", "Intl", "encodeURI", "encodeURIComponent", "decodeURI",
    "decodeURIComponent", "escape", "unescape", "Iterator", "WeakRef", "FinalizationRegistry",
    "eval", "performance", "console", "Blob", "File", "FormData", "Request", "Response",
    "TextEncoder", "TextDecoder", "TextEncoderStream", "TextDecoderStream", "btoa", "atob",
    "queueMicrotask", "setTimeout", "clearTimeout", "setInterval", "clearInterval", "DOMException",
    "AbortController", "AbortSignal", "structuredClone", "ReadableStream",
    "ReadableStreamDefaultReader", "ReadableStreamDefaultController", "WritableStream",
    "WritableStreamDefaultWriter", "WritableStreamDefaultController", "TransformStream",
    "TransformStreamDefaultController", "CompressionStream", "DecompressionStream", "URL",
    "URLSearchParams", "URLPattern", "Event", "CustomEvent", "EventTarget", "MessageEvent",
    "MessagePort", "MessageChannel", "BroadcastChannel", "Headers", "Crypto", "CryptoKey",
    "SubtleCrypto", "crypto", "Navigator", "navigator", "CountQueuingStrategy",
    "ByteLengthQueuingStrategy", "SuppressedError", "DisposableStack", "AsyncDisposableStack",
};

std::span<const char* const> rtBuiltinGlobalNames() { return kGlobalObjectNames; }

// The builtin globals no thread makes until it reads one (selfhost_objects.h):
// on a global object, an accessor that answers the object, and that an
// assignment replaces by the property any other builtin's name has.
// `WebAssembly` is one only in an image that has the API (wasm_hooks.h).
bool rtIsBuiltinGlobalName(std::string_view name) {
    const auto same = [&](const char* n) { return name == n; };
    return std::any_of(std::begin(kGlobalObjectNames), std::end(kGlobalObjectNames), same) ||
           name == "Temporal" || (name == "WebAssembly" && runtime::rtWasmHooks() != nullptr);
}

static uint64_t getTemporal(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return runtime::rtSelfHostedObject(runtime::SelfHostedObject::Temporal).rawBits();
}

static uint64_t getWebAssembly(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return runtime::rtWasmHooks()->namespaceObject().rawBits();
}

static uint64_t replaceLazyGlobal(const char* name, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    runtime::RootedArgs args(argc, argv);
    Rooted<Value> glob{Value(thisBits)};
    if (!rtRealmOfGlobal(glob.get())) return Value::fromUndefined().rawBits();
    Rooted<Value> value{args[0]};
    Rooted<Value> key{runtime::rtMakeString(name)};
    bronze_elem_delete(glob.get().rawBits(), key.get().rawBits(), /*strict=*/false);
    glob.get().asObject<ObjectHeader>()->setProp(runtime::rtHeap(), runtime::rtArena(), key, value, nullptr,
                                                 /*enumerable=*/false, /*defineOwn=*/true);
    runtime::rtNoteGlobalObjectWrite(glob.get().asObject<ObjectHeader>(), PropertyKey::fromValue(key.get()));
    return Value::fromUndefined().rawBits();
}

static uint64_t setTemporal(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return replaceLazyGlobal("Temporal", thisBits, argc, argv);
}

static uint64_t setWebAssembly(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return replaceLazyGlobal("WebAssembly", thisBits, argc, argv);
}

// The builtin globals lockdown pins: after it the global BINDING is read-only
// and not configurable in every realm of the thread, as the object it names
// is frozen. `Math = x`, `globalThis.Number = f` and a defineProperty over
// either are refused (a TypeError in strict code), which no standard engine
// does and which is the point: with the object frozen and the name pinned, a
// read of `Math.sin` or `Number.isInteger` in a locked-down realm is the
// builtin with no proof about the program, and every thread is locked down
// (rtDefaultRealm), so the compiler lowers the call inline whatever else the
// program mentions (types::inferModule).
static bool isPinnedGlobalName(std::string_view name) {
    return name == "Math" || name == "Number" || name == "Array" || name == "Atomics";
}

void rtPinLockedGlobals() {
    if (g_realmTlsGone) return;
    ShadowStackFrame frame;
    for (Realm* r : g_realmTls.liveRealms) {
        if (r == nullptr) continue;
        Rooted<Value> glob{r->globalObject()};
        if (!glob.get().isObject()) continue;
        for (const char* name : kGlobalObjectNames) {
            if (!isPinnedGlobalName(name) || runtime::rtHostShadowsBuiltin(name)) continue;
            Value resolved = Value::fromUndefined();
            if (!runtime::rtResolveBuiltinGlobal(name, resolved)) continue;
            Rooted<Value> val{resolved};
            Rooted<Value> key{runtime::rtMakeString(name)};
            Rooted<Value> desc{Value(bronze_create_object())};
            Rooted<Value> no{Value::fromBool(false)};
            for (const char* field : {"writable", "enumerable", "configurable"}) {
                Rooted<Value> fkey{runtime::rtMakeString(field)};
                desc.get().asObject<ObjectHeader>()->setProp(runtime::rtHeap(), runtime::rtArena(), fkey, no);
            }
            Rooted<Value> vkey{runtime::rtMakeString("value")};
            desc.get().asObject<ObjectHeader>()->setProp(runtime::rtHeap(), runtime::rtArena(), vkey, val);
            runtime::RootedBlock args(3);
            args.set(0, glob.get());
            args.set(1, key.get());
            args.set(2, desc.get());
            runtime::rtObjectDefineOwnProperty(3, args.data(), /*throwOnRefusal=*/false);
        }
    }
}

Realm::Realm(bool deferInit) {
    if (!deferInit) {
        initGlobalObject(Value::fromUndefined());
    }
}

Realm::Realm(Value customGlobal) {
    initGlobalObject(customGlobal);
}

void Realm::initGlobalObject(Value customGlobal) {
    ShadowStackFrame frame;
    Rooted<Value> rootCustom{customGlobal};
    if (rootCustom.get().isObject()) {
        globalObject_ = rootCustom.get();
    } else {
        Rooted<Value> glob{Value::fromObject(
            ObjectHeader::create(runtime::rtHeap(), runtime::rtArena(),
                                 runtime::rtRootShapeForPrototype(
                                     runtime::rtPlainObjectShape()->prototypeValue())))};
        glob.get().asObject<HeapObjectHeader>()->flags = BRONZE_ABI_OBJ_FLAGS_PLAIN;
        globalObject_ = glob.get();
    }

    Rooted<Value> globRoot{globalObject_};
    // Marked as a prototype is, before it holds anything (so on a root of its
    // own): no set site then caches a slot of it (ObjectHeader::setProp's
    // install refuses a marked shape), so every write of a builtin's binding
    // reaches rtNoteGlobalObjectWrite, which empties the global-read cells
    // that cached the old one.
    Shape::markObjectAsPrototype(runtime::rtArena(), globRoot.get().asObject<ObjectHeader>());

    for (const char* name : kGlobalObjectNames) {
        Value resolved = Value::fromUndefined();
        if (!runtime::rtResolveBuiltinGlobal(name, resolved)) {
            fatal((std::string("internal: global object population lists '") + name +
                            "', a name the builtin ladder cannot resolve")
                               .c_str());
        }
        Rooted<Value> val{resolved};
        Rooted<Value> key{runtime::rtMakeString(name)};
        // A realm made after lockdown gets the pinned names pinned from the
        // start (rtPinLockedGlobals).
        const bool pinned = runtime::rtLockedDown() && isPinnedGlobalName(name);
        globRoot.get().asObject<ObjectHeader>()->setProp(
            runtime::rtHeap(), runtime::rtArena(), key, val, nullptr,
            /*enumerable=*/false, /*defineOwn=*/true, nullptr, nullptr,
            /*writable=*/!pinned, /*configurable=*/!pinned);
    }
    {
        Rooted<Value> key{runtime::rtMakeString("Temporal")};
        Rooted<Value> getter{runtime::rtNativeFunction(getTemporal, 0, "get Temporal", 0)};
        Rooted<Value> setter{runtime::rtNativeFunction(setTemporal, 0, "set Temporal", 1)};
        ObjectHeader::defineAccessor(runtime::rtHeap(), runtime::rtArena(), globRoot, key, getter, setter,
                                     /*enumerable=*/false);
    }
    if (runtime::rtWasmHooks()) {
        Rooted<Value> key{runtime::rtMakeString("WebAssembly")};
        Rooted<Value> getter{runtime::rtNativeFunction(getWebAssembly, 0, "get WebAssembly", 0)};
        Rooted<Value> setter{runtime::rtNativeFunction(setWebAssembly, 0, "set WebAssembly", 1)};
        ObjectHeader::defineAccessor(runtime::rtHeap(), runtime::rtArena(), globRoot, key, getter, setter,
                                     /*enumerable=*/false);
    }

    for (const auto& entry : hostGlobals_) {
        // Skipped for the same reason `rtDefineHostGlobalOnLiveRealms` skips
        // it: the bare-name ladder asks the builtins first, so a host global
        // named `Math` is unreachable by name — and writing it here made the
        // property disagree with the name on every realm built after the
        // registration, which is one object called `Math` in a program and
        // another one in the realm beside it.
        if (!runtime::rtHostShadowsBuiltin(entry.first)) {
            if (Value builtin = Value::fromUndefined();
                runtime::rtResolveBuiltinGlobal(entry.first, builtin)) {
                continue;
            }
        }
        if (entry.second.isHole()) {
            // A pending lazy name: its accessor pair, not a value.
            if (const runtime::LazyGlobalAccessorHook hook = runtime::rtLazyGlobalAccessorHook()) {
                globRoot.set(hook(globRoot.get(), entry.first));
            }
            continue;
        }
        Rooted<Value> key{runtime::rtMakeString(entry.first)};
        Rooted<Value> val{entry.second};
        globRoot.get().asObject<ObjectHeader>()->setProp(
            runtime::rtHeap(), runtime::rtArena(), key, val, nullptr,
            /*enumerable=*/false, /*defineOwn=*/true);
    }

    {
        const std::pair<const char*, Value> values[] = {
            {"Infinity", Value::fromDouble(std::numeric_limits<double>::infinity())},
            {"NaN", Value::fromDouble(std::numeric_limits<double>::quiet_NaN())},
            {"undefined", Value::fromUndefined()},
        };
        for (const auto& entry : values) {
            Rooted<Value> val{entry.second};
            Rooted<Value> key{runtime::rtMakeString(entry.first)};
            globRoot.get().asObject<ObjectHeader>()->setProp(
                runtime::rtHeap(), runtime::rtArena(), key, val, nullptr,
                /*enumerable=*/false, /*defineOwn=*/true, /*receiver=*/nullptr,
                /*refused=*/nullptr, /*writable=*/false, /*configurable=*/false);
        }
    }

    Rooted<Value> key{runtime::rtMakeString("globalThis")};
    globRoot.get().asObject<ObjectHeader>()->setProp(
        runtime::rtHeap(), runtime::rtArena(), key, globRoot, nullptr,
        /*enumerable=*/false, /*defineOwn=*/true);

    // From here on its writes are watched (rtNoteGlobalObjectWrite); the
    // population above is the builtins themselves.
    runtime::rtWatchGlobalObjectRoot(globRoot.get().asObject<ObjectHeader>()->shape->root);
    globalObject_ = globRoot.get();
}

void Realm::visitRoots(const Heap::RootVisitor& visit) {
    if (globalObject_.isObject()) {
        visit(globalObject_);
    }
    if (globalEnv_.isObject()) {
        visit(globalEnv_);
    }
    // The published module namespaces. A root SOURCE and not a fixed slot:
    // the namespace objects live in the moving heap, and a later unit reads
    // them through the registry long after the unit that published them ran.
    for (auto& entry : moduleRegistry_) {
        if (entry.ns.isObject()) visit(entry.ns);
        visit(entry.error);
        visit(entry.completion);
    }
    for (auto& entry : waitingUnits_) visit(entry.second);
    for (auto& [name, binding] : scriptScope_) {
        visit(binding.read);
        visit(binding.write);
    }
    for (auto& entry : hostGlobals_) visit(entry.second);
    for (Value& replaced : replacedBuiltins_) visit(replaced);
    for (IntrinsicAddition& a : intrinsicAdditions_) {
        visit(a.key);
        visit(a.value);
    }
    for (GlobalReadEntry& e : globalReads_) {
        if (e.kind == 1) visit(e.value);
    }
}

Realm* rtDefaultRealm() {
    if (!g_defaultRealm) {
        runtime::rtArmThreadTeardown();
        auto* r = new Realm(/*deferInit=*/true);
        g_defaultRealm = r;
        g_realmTls.liveRealms.push_back(r);
        assignSlot(r);
        syncTlsRealmSlot();
        runtime::rtAdoptPreRealmHostGlobals(*r);
        runtime::rtAdoptPreRealmFunctionSingletons(r->slot());
        r->initGlobalObject(Value::fromUndefined());
    }
    return g_defaultRealm;
}

Realm* rtHostGlobalRealm() {
    if (!g_realmTlsGone && !g_realmTls.realmStack.empty()) return g_realmTls.realmStack.back();
    return g_defaultRealm;
}

Realm* rtRealmOfGlobal(Value glob) {
    if (g_realmTlsGone || !glob.isObject()) return nullptr;
    for (Realm* r : g_realmTls.liveRealms) {
        if (r && r->globalObject().rawBits() == glob.rawBits()) return r;
    }
    return nullptr;
}

Realm* rtCurrentRealm() {
    if (!g_realmTlsGone && !g_realmTls.realmStack.empty()) {
        return g_realmTls.realmStack.back();
    }
    return rtDefaultRealm();
}

Realm* rtCreateRealm(Value customGlobal) {
    ShadowStackFrame frame;
    Rooted<Value> rootCustom{customGlobal};
    (void)rtDefaultRealm();
    auto* realm = new Realm(/*deferInit=*/true);
    g_realmTls.liveRealms.push_back(realm);
    assignSlot(realm);
    realm->initGlobalObject(rootCustom.get());
    return realm;
}

static std::mutex g_realmDestroyHooksMu;

static std::vector<RealmDestroyHook>& realmDestroyHooks() {
    static auto* hooks = new std::vector<RealmDestroyHook>();
    return *hooks;
}

void rtAddRealmDestroyHook(RealmDestroyHook hook) {
    if (!hook) return;
    std::lock_guard<std::mutex> lock(g_realmDestroyHooksMu);
    auto& hooks = realmDestroyHooks();
    if (std::find(hooks.begin(), hooks.end(), hook) == hooks.end()) hooks.push_back(hook);
}

void rtDestroyRealm(Realm* realm) {
    if (g_realmTlsGone || !realm || realm == g_defaultRealm) return;
    std::vector<RealmDestroyHook> hooks;
    {
        std::lock_guard<std::mutex> lock(g_realmDestroyHooksMu);
        hooks = realmDestroyHooks();
    }
    for (RealmDestroyHook hook : hooks) hook(realm);
    bool wasActive = (!g_realmTls.realmStack.empty() && g_realmTls.realmStack.back() == realm);
    std::erase(g_realmTls.realmStack, realm);
    // A suspended stack (a compartment's fiber) may have it entered too.
    runtime::forEachSwitchedStackLocal(g_realmStackLocal, [realm](void* box) {
        if (box) std::erase(*static_cast<std::vector<Realm*>*>(box), realm);
    });
    if (g_activeRealm == realm) g_activeRealm = nullptr;
    std::erase(g_realmTls.liveRealms, realm);
    const uint32_t slot = realm->slot();
    if (slot != 0 && slot < g_realmTls.slotRealms.size()) g_realmTls.slotRealms[slot] = nullptr;
    if (wasActive) activateTopRealm();
    // Its module instances (environments, caches) and its function
    // singletons go with it; nothing of it can run again, since a call into
    // one of its functions is refused (embed::call).
    runtime::rtReleaseRealmModuleInstances(slot);
    delete realm;
    if (wasActive) {
        runtime::rtInvalidateGlobalCaches();
        runtime::rtInvalidateModuleFnSlots();
    }
}

void rtEnterRealm(Realm* realm) {
    if (!realm || g_realmTlsGone) return;
    const uint32_t prevSlot = currentRealmSlotOf();
    g_realmTls.realmStack.push_back(realm);
    activateTopRealm();
    runtime::rtInvalidateGlobalCaches();
    if (currentRealmSlotOf() != prevSlot) runtime::rtInvalidateModuleFnSlots();
}

void rtExitRealm() {
    if (!g_realmTlsGone && !g_realmTls.realmStack.empty()) {
        const uint32_t prevSlot = currentRealmSlotOf();
        g_realmTls.realmStack.pop_back();
        activateTopRealm();
        runtime::rtInvalidateGlobalCaches();
        if (currentRealmSlotOf() != prevSlot) runtime::rtInvalidateModuleFnSlots();
    }
}

void rtVisitRealmRoots(const Heap::RootVisitor& visit) {
    if (g_realmTlsGone) return;
    for (Realm* r : g_realmTls.liveRealms) {
        if (r) {
            r->visitRoots(visit);
        }
    }
}

namespace {

// The builtins win over the registry (bronze_global_get's ladder), so a host
// global spelled like one is not written to the global object.
bool builtinOwnsName(const std::string& name) {
    if (runtime::rtHostShadowsBuiltin(name)) return false;
    Value builtin = Value::fromUndefined();
    return runtime::rtResolveBuiltinGlobal(name, builtin);
}

}  // namespace

void rtDefineHostGlobalAccessorOnRealm(Realm* r, const std::string& name, Value getter,
                                       Value setter, bool configurable) {
    if (!r || name == "globalThis" || builtinOwnsName(name)) return;
    ShadowStackFrame frame;
    Rooted<Value> get{getter};
    Rooted<Value> set{setter};
    Rooted<Value> key{runtime::rtMakeString(name)};
    Rooted<Value> glob{r->globalObject()};
    if (!glob.get().isObject()) return;
    {
        const PropertyKey pkey = PropertyKey::fromValue(key.get());
        auto* obj = glob.get().asObject<ObjectHeader>();
        PropertyInfo own;
        if (obj->shape && obj->shape->lookupProperty(pkey, own)) {
            // A non-configurable accessor registered again (an unforgeable
            // `location`): no delete can remove it, so the pair is rewritten
            // in its slots, both halves, an absent setter included.
            if (own.accessor && !own.configurable) {
                obj->setSlot(own.slot, get.get());
                obj->setSlot(own.slot + 1, set.get());
                runtime::rtBumpGlobalReadEpoch();
                return;
            }
            bronze_elem_delete(glob.get().rawBits(), key.get().rawBits(), /*strict=*/false);
        }
    }
    ObjectHeader::defineAccessor(runtime::rtHeap(), runtime::rtArena(), glob, key, get, set,
                                 /*enumerable=*/true, configurable);
    r->setGlobalObject(glob.get());
}

void rtDefineHostGlobalOnRealm(Realm* r, const std::string& name, Value value, bool readOnly) {
    if (!r) return;
    if (name == "globalThis") return;
    // The bare-name ladder's order, mirrored exactly (rt_state.cpp
    // `bronze_global_get`): the builtins a host may shadow
    // (rtHostShadowsBuiltin: `performance`, `Intl`) take the host's value, and
    // every other builtin wins over the registry — so writing one here would
    // make `globalThis.Math` and bare `Math` two different objects.
    if (!runtime::rtHostShadowsBuiltin(name)) {
        if (Value builtin = Value::fromUndefined();
            runtime::rtResolveBuiltinGlobal(name, builtin)) {
            return;
        }
    }
    ShadowStackFrame frame;
    Rooted<Value> val{value};
    Rooted<Value> key{runtime::rtMakeString(name)};
    {
        Rooted<Value> glob{r->globalObject()};
        if (!glob.get().isObject()) return;
        // A lazy name's accessor (host_globals.h) gives way to the value:
        // setProp will not turn an accessor into a data property.
        {
            const PropertyKey pkey = PropertyKey::fromValue(key.get());
            auto* obj = glob.get().asObject<ObjectHeader>();
            PropertyInfo own;
            const bool has = obj->shape && obj->shape->lookupProperty(pkey, own);
            // A Readonly name registered again: its property is
            // non-configurable, so the page cannot delete or redefine it and
            // neither can a delete here. The host's new value goes into its
            // slot.
            if (has && !own.accessor && !own.configurable && own.repr == SlotRepr::Boxed) {
                obj->setSlot(own.slot, val.get());
                runtime::rtBumpGlobalReadEpoch();
                return;
            }
            // A read-only property, or one becoming read-only, is redefined
            // from scratch for the same reason: setProp keeps the attributes
            // of a property it finds. So is a non-enumerable one: the
            // builtin's binding of a name the host provides instead
            // (`setTimeout`), which would otherwise keep the builtin's
            // non-enumerable attribute.
            if (has && (own.accessor || !own.writable || readOnly || !own.enumerable)) {
                bronze_elem_delete(glob.get().rawBits(), key.get().rawBits(), /*strict=*/false);
            }
        }
        // Enumerable, as a browser's Window members are. A Readonly one is
        // also non-configurable, as WebIDL's [LegacyUnforgeable] members
        // (`window`, `document`, `top`) are.
        glob.get().asObject<ObjectHeader>()->setProp(runtime::rtHeap(), runtime::rtArena(), key,
                                                     val, nullptr,
                                                     /*enumerable=*/true, /*defineOwn=*/true,
                                                     nullptr, nullptr, /*writable=*/!readOnly,
                                                     /*configurable=*/!readOnly);
        // setProp can transition the shape and the write allocates, so the
        // realm's handle is refreshed from the rooted copy rather than left
        // pointing at whatever the collector moved out from under it.
        r->setGlobalObject(glob.get());
    }
}

void rtDefineLazyHostGlobalOnRealm(Realm* r, const std::string& name) {
    const runtime::LazyGlobalAccessorHook hook = runtime::rtLazyGlobalAccessorHook();
    if (!hook || !r || name == "globalThis") return;
    if (!runtime::rtHostShadowsBuiltin(name)) {
        if (Value builtin = Value::fromUndefined();
            runtime::rtResolveBuiltinGlobal(name, builtin)) {
            return;
        }
    }
    ShadowStackFrame frame;
    Rooted<Value> glob{r->globalObject()};
    if (!glob.get().isObject()) return;
    glob.set(hook(glob.get(), name));
    r->setGlobalObject(glob.get());
}

void rtTeardownThreadRealms() {
    if (g_realmTlsGone) return;
    auto live = std::move(g_realmTls.liveRealms);
    g_realmTls.liveRealms.clear();
    g_realmTls.liveRealms.shrink_to_fit();
    if (!live.empty()) {
        std::vector<RealmDestroyHook> hooks;
        {
            std::lock_guard<std::mutex> lock(g_realmDestroyHooksMu);
            hooks = realmDestroyHooks();
        }
        for (Realm* r : live) {
            if (!r) continue;
            for (RealmDestroyHook hook : hooks) hook(r);
            runtime::rtReleaseRealmModuleInstances(r->slot());
        }
    }
    g_realmTls.realmStack.clear();
    g_realmTls.realmStack.shrink_to_fit();
    g_defaultRealm = nullptr;
    g_activeRealm = nullptr;
    syncTlsRealmSlot();
    g_realmTls.slotRealms.clear();
    g_realmTls.slotRealms.shrink_to_fit();
    for (Realm* r : live) {
        delete r;
    }
}

}  // namespace bronze
