// The realm's module registry. module_registry.h states what it is for; this
// file is the storage, the two intrinsics the linker's generated source calls,
// and nothing else.

#include "runtime/module_registry.h"

#include "runtime/promise.h"

#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// A path argument as text. The specifier keys the compiler writes are ASCII
// file paths it produced itself, so this is a read and never a coercion that
// could run user code — but it goes through the ordinary string check anyway,
// because the intrinsic is a global and a program can reach it.
bool pathArgument(Value v, std::string& out) {
    if (!v.isString()) return false;
    out = rtUtf8Chars(v.asString<StringHeader>());
    return true;
}

uint64_t modulePublish(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    std::string path;
    if (!pathArgument(args[0], path)) {
        return rtThrowTypeError("__bronze_module_publish: the first argument must be a string")
            .rawBits();
    }
    if (std::string unit; pathArgument(args[2], unit)) rtModuleBegin(path, args[1], unit);
    else rtModulePublish(path, args[1]);
    return Value::fromUndefined().rawBits();
}

uint64_t moduleRan(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (std::string path; pathArgument(args[0], path)) rtModuleRan(path);
    return Value::fromUndefined().rawBits();
}

ModuleInstance* instanceOf(const std::string& path) {
    Realm* realm = rtCurrentRealm();
    if (!realm) return nullptr;
    for (ModuleInstance& entry : realm->moduleRegistry()) {
        if (entry.path == path) return &entry;
    }
    return nullptr;
}

uint64_t moduleLookup(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    std::string path;
    if (!pathArgument(args[0], path)) {
        return rtThrowTypeError("__bronze_module_lookup: the first argument must be a string")
            .rawBits();
    }
    if (Value error; rtModuleError(path, error)) rtThrow(error);
    Value found;
    if (!rtModuleLookup(path, found)) {
        // The compiler only emits this call for a path it SAW in the registry,
        // so a miss means the registry changed between the compile and the run
        // — a realm was destroyed, or an app reloaded mid-compile. Thrown
        // rather than fatal: the host can report it and carry on.
        return rtThrowTypeError("__bronze_module_lookup: no module instance published for " + path)
            .rawBits();
    }
    return found.rawBits();
}

uint64_t moduleReady(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    std::string path;
    return (pathArgument(args[0], path) ? rtModuleCompletion(path) : Value::fromUndefined()).rawBits();
}

}  // namespace

void rtModulePublish(const std::string& path, Value ns) {
    rtModuleBegin(path, ns, {});
    rtModuleRan(path);
}

void rtModuleBegin(const std::string& path, Value ns, const std::string& unit) {
    Realm* realm = rtCurrentRealm();
    if (!realm) return;
    ModuleInstance now{path, ns, unit, ModuleInstance::State::Running, Value::fromUndefined(), Value::fromUndefined()};
    // One that is come to after the program's first `await`.
    for (const auto& [waiting, promise] : realm->waitingUnits()) {
        if (!unit.empty() && waiting == unit) now.completion = promise;
    }
    if (ModuleInstance* before = instanceOf(path)) {
        if (before->state == ModuleInstance::State::Claimed && before->unit == unit) now.completion = before->completion;
        *before = std::move(now);
    } else {
        realm->moduleRegistry().push_back(std::move(now));
    }
}

void rtModuleClaim(const std::string& path, const std::string& unit, Value end) {
    Realm* realm = rtCurrentRealm();
    if (!realm || instanceOf(path)) return;
    const Value none = Value::fromUndefined();
    realm->moduleRegistry().push_back({path, none, unit, ModuleInstance::State::Claimed, none, end});
}

bool rtModuleClaimFailed(const std::string& path, Value error) {
    ModuleInstance* entry = instanceOf(path);
    if (!entry || entry->state != ModuleInstance::State::Claimed) return false;
    entry->state = ModuleInstance::State::Failed;
    entry->error = error;
    return true;
}

void rtModuleReleaseUnit(const std::string& unit) {
    Realm* realm = rtCurrentRealm();
    if (!realm) return;
    std::erase_if(realm->moduleRegistry(), [&](const ModuleInstance& entry) {
        return entry.unit == unit && entry.state == ModuleInstance::State::Claimed;
    });
}

void rtModuleRan(const std::string& path) {
    ModuleInstance* entry = instanceOf(path);
    if (!entry) return;
    entry->state = ModuleInstance::State::Ran;
    entry->completion = Value::fromUndefined();
}

void rtModuleUnitWaits(const std::string& unit, Value promise) {
    Realm* realm = rtCurrentRealm();
    if (!realm || unit.empty()) return;
    // Those that have ended come to no further module.
    std::erase_if(realm->waitingUnits(), [&](const auto& waiting) {
        return waiting.first == unit || rtPromiseStateOf(waiting.second) != PromiseState::Pending;
    });
    realm->waitingUnits().emplace_back(unit, promise);
    for (ModuleInstance& entry : realm->moduleRegistry()) {
        // (One that was claimed has its own.)
        if (entry.unit == unit && entry.state == ModuleInstance::State::Running && !entry.completion.isObject()) {
            entry.completion = promise;
        }
    }
}

Value rtModuleCompletion(const std::string& path) {
    const ModuleInstance* entry = instanceOf(path);
    return entry && entry->isPending() ? entry->completion : Value::fromUndefined();
}

void rtModuleUnitFailed(const std::string& unit, Value error) {
    Realm* realm = rtCurrentRealm();
    if (!realm || unit.empty()) return;
    for (ModuleInstance& entry : realm->moduleRegistry()) {
        if (entry.unit != unit || entry.state != ModuleInstance::State::Running) continue;
        entry.state = ModuleInstance::State::Failed;
        entry.error = error;
    }
}

bool rtModuleError(const std::string& path, Value& error) {
    const ModuleInstance* entry = instanceOf(path);
    if (!entry) return false;
    if (entry->state == ModuleInstance::State::Running && entry->completion.isObject() &&
        rtPromiseStateOf(entry->completion) == PromiseState::Rejected) {
        const std::string unit = entry->unit;
        rtModuleUnitFailed(unit, rtPromiseResultOf(entry->completion));
    }
    if (entry->state != ModuleInstance::State::Failed) return false;
    error = entry->error;
    return true;
}

bool rtModuleLookup(const std::string& path, Value& out) {
    const ModuleInstance* entry = instanceOf(path);
    if (!entry || entry->state == ModuleInstance::State::Failed || entry->state == ModuleInstance::State::Claimed) return false;
    out = entry->ns;
    return true;
}

bool rtModuleHasRun(const std::string& path) {
    const ModuleInstance* entry = instanceOf(path);
    return entry && entry->state == ModuleInstance::State::Ran;
}

bool rtModuleRegistryInvalidate(const std::string& path) {
    Realm* realm = rtCurrentRealm();
    if (!realm) return false;
    auto& reg = realm->moduleRegistry();
    for (auto it = reg.begin(); it != reg.end(); ++it) {
        if (it->path == path) {
            reg.erase(it);
            return true;
        }
    }
    return false;
}

void rtModuleRegistryClear() {
    Realm* realm = rtCurrentRealm();
    if (realm) {
        realm->moduleRegistry().clear();
        realm->waitingUnits().clear();
        realm->setModuleGeneration(0);
    }
    // The old page's scripts go with its modules: the new one declares the
    // same names again.
    rtScriptScopeClear();
}

uint64_t rtModuleRegistryGeneration() {
    static thread_local uint64_t last = 0;
    Realm* realm = rtCurrentRealm();
    if (!realm) return 0;
    if (realm->moduleGeneration() == 0) realm->setModuleGeneration(++last);
    return realm->moduleGeneration();
}

std::vector<std::string> rtModuleRegistryPaths() {
    std::vector<std::string> out;
    Realm* realm = rtCurrentRealm();
    if (!realm) return out;
    out.reserve(realm->moduleRegistry().size());
    for (const auto& entry : realm->moduleRegistry()) out.push_back(entry.path);
    return out;
}

std::vector<std::string> rtModuleRegistryRunning() {
    std::vector<std::string> out;
    if (Realm* realm = rtCurrentRealm()) {
        for (const ModuleInstance& entry : realm->moduleRegistry()) {
            // One whose await was rejected has failed, whoever has asked since.
            if (Value error; !rtModuleError(entry.path, error) && entry.isPending()) {
                out.push_back(entry.path);
            }
        }
    }
    return out;
}

Value rtModuleRegistryIntrinsic(const std::string& name) {
    if (name == "__bronze_module_publish") {
        return rtNativeFunction(modulePublish, 2, "__bronze_module_publish", 3);
    }
    if (name == "__bronze_module_ran") return rtNativeFunction(moduleRan, 1, "__bronze_module_ran", 1);
    if (name == "__bronze_module_ready") return rtNativeFunction(moduleReady, 1, "__bronze_module_ready", 1);
    if (name == "__bronze_module_lookup") {
        return rtNativeFunction(moduleLookup, 1, "__bronze_module_lookup", 1);
    }
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
