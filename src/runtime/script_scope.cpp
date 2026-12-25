// The realm's script scope. script_scope.h states what it is for; this file is
// the lookups and the intrinsics a classic script's prologue calls.

#include "runtime/script_scope.h"

#include <algorithm>
#include <string_view>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/host_globals.h"
#include "runtime/object.h"
#include "runtime/property_key.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"

namespace bronze::runtime {

extern "C" uint64_t bronze_dynamic_call(uint64_t calleeBits, uint64_t thisBits, uint32_t argc,
                                        const uint64_t* argvBits);

namespace {

std::vector<std::string> namesOf(Value list) {
    std::vector<std::string> out;
    if (!list.isString()) return out;
    const std::string text = rtUtf8Chars(list.asString<StringHeader>());
    for (size_t at = 0; at < text.size();) {
        const size_t comma = std::min(text.find(',', at), text.size());
        out.push_back(text.substr(at, comma - at));
        at = comma + 1;
    }
    return out;
}

ScriptBinding* find(const std::string& name) {
    Realm* realm = rtCurrentRealm();
    if (!realm || realm->scriptScope().empty()) return nullptr;
    const auto it = realm->scriptScope().find(name);
    return it == realm->scriptScope().end() ? nullptr : &it->second;
}

// HasRestrictedGlobalProperty (9.1.1.4.14): a var or function some script
// declared. The names a host or the language provides may be shadowed.
bool declaredAsVar(const std::string& name) {
    if (rtHostGlobalRegistered(name) || rtIsBuiltinGlobalName(name)) return false;
    Rooted<Value> glob{rtGlobalThisObject()};
    if (!glob.get().isObject()) return false;
    Rooted<Value> key{rtMakeString(name)};
    const PropertyKey pkey = PropertyKey::fromValue(key.get());
    const auto* obj = glob.get().asObject<ObjectHeader>();
    PropertyInfo info;
    return obj->shape && obj->shape->lookupProperty(pkey, info) && !info.configurable;
}

uint64_t declare(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const std::vector<std::string> lexical = namesOf(args[0]), vars = namesOf(args[1]);
    const auto twice = [](const std::string& name) {
        return rtThrowSyntaxError("Identifier '" + name + "' has already been declared").rawBits();
    };
    for (const std::string& name : lexical)
        if (find(name) || declaredAsVar(name)) return twice(name);
    for (const std::string& name : vars)
        if (find(name)) return twice(name);
    if (lexical.empty()) return Value::fromUndefined().rawBits();
    auto& scope = rtCurrentRealm()->scriptScope();
    for (const std::string& name : lexical) scope.emplace(name, ScriptBinding{});
    // What answered to these names before no longer does.
    rtInvalidateGlobalReadCells();
    return Value::fromUndefined().rawBits();
}

uint64_t constants(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    uint32_t i = 0;
    for (const std::string& name : namesOf(args[0])) {
        ScriptBinding* b = find(name);
        ++i;
        if (!b || i >= argc) continue;
        b->state = ScriptBinding::State::Constant;
        b->read = args[i];
    }
    return Value::fromUndefined().rawBits();
}

uint64_t variables(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    uint32_t i = 0;
    for (const std::string& name : namesOf(args[0])) {
        if (ScriptBinding* b = find(name)) {
            b->state = ScriptBinding::State::Variable;
            b->index = i;
            b->read = args[1];
            b->write = args[2];
        }
        ++i;
    }
    return Value::fromUndefined().rawBits();
}

[[noreturn]] void throwDeadZone(const std::string& name) {
    rtThrowReferenceError("Cannot access '" + name + "' before initialization");
}

}  // namespace

bool rtScriptScopeRead(const std::string& name, Value& out, bool& cacheable) {
    const ScriptBinding* b = find(name);
    if (!b) return false;
    cacheable = b->state == ScriptBinding::State::Constant;
    if (b->state == ScriptBinding::State::DeadZone) throwDeadZone(name);
    if (cacheable) {
        out = b->read;
        return true;
    }
    const uint64_t index = Value::fromDouble(b->index).rawBits();
    out = Value(bronze_dynamic_call(b->read.rawBits(), Value::fromUndefined().rawBits(), 1, &index));
    return true;
}

bool rtScriptScopeWrite(const std::string& name, Value value) {
    const ScriptBinding* b = find(name);
    if (!b) return false;
    if (b->state == ScriptBinding::State::DeadZone) throwDeadZone(name);
    if (b->state == ScriptBinding::State::Constant) rtThrowTypeError("Assignment to constant variable.");
    const uint64_t argv[2] = {Value::fromDouble(b->index).rawBits(), value.rawBits()};
    bronze_dynamic_call(b->write.rawBits(), Value::fromUndefined().rawBits(), 2, argv);
    return true;
}

bool rtScriptScopeHas(const std::string& name) { return find(name) != nullptr; }

std::vector<std::string> rtScriptScopeNames() {
    std::vector<std::string> out;
    if (Realm* realm = rtCurrentRealm())
        for (const auto& entry : realm->scriptScope()) out.push_back(entry.first);
    std::sort(out.begin(), out.end());
    return out;
}

void rtScriptScopeClear() {
    Realm* realm = rtCurrentRealm();
    if (!realm || realm->scriptScope().empty()) return;
    realm->scriptScope().clear();
    rtInvalidateGlobalReadCells();
}

Value rtScriptScopeIntrinsic(const std::string& name) {
    if (name == "__bronze_script_declare") return rtNativeFunction(declare, 2, "__bronze_script_declare", 2);
    if (name == "__bronze_script_const") return rtNativeFunction(constants, 2, "__bronze_script_const", 2);
    if (name == "__bronze_script_let") return rtNativeFunction(variables, 3, "__bronze_script_let", 3);
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
