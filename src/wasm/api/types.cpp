#include "wasm/api/internal.h"

#include "runtime/builtin_object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"

// The types of WebAssembly's objects as JS descriptors, and
// WebAssembly.Function, which makes a function of a type of a JS one.

namespace bronze::wasm::api {

using runtime::rtThrowTypeError;

namespace {

void addTypeName(Rooted<Value>& descriptor, const char* name, ValType type) {
    Rooted<Value> text{runtime::rtMakeString(valTypeName(type))};
    define(descriptor, name, text);
}

void addBoolean(Rooted<Value>& descriptor, const char* name, bool given) {
    Rooted<Value> value{Value::fromBool(given)};
    define(descriptor, name, value);
}

void addTypeNames(Rooted<Value>& descriptor, const char* name, std::span<const ValType> types) {
    Rooted<Value> list{Value(bronze_create_array(0))};
    for (const ValType type : types) {
        const Value text = runtime::rtMakeString(valTypeName(type));
        bronze_array_append(list.get().rawBits(), text.rawBits());
    }
    define(descriptor, name, list);
}

void addLimits(Rooted<Value>& descriptor, const Limits& limits) {
    Rooted<Value> minimum{fromAddress(limits.min, limits.is64)};
    define(descriptor, "minimum", minimum);
    if (limits.hasMax) {
        Rooted<Value> maximum{fromAddress(limits.max, limits.is64)};
        define(descriptor, "maximum", maximum);
    }
    addTypeName(descriptor, "address", limits.addressType());
}

uint64_t construct(uint64_t env, uint64_t made, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> prototype{newTargetPrototype(env, made, "Function")};
    RootedArgs args{argc, argv};
    const std::string where = "WebAssembly.Function()";
    if (!args[0].isObject()) rtThrowTypeError(where + ": Argument 0 must be a function type");
    Rooted<Value> descriptor{args[0]};
    const std::vector<ValType> params = readValTypes(descriptor, "parameters", kMaxParams, where);
    const std::vector<ValType> results = readValTypes(descriptor, "results", kMaxResults, where);
    if (!runtime::rtIsCallableValue(args[1])) rtThrowTypeError(where + ": Argument 1 must be a function");

    Rooted<Value> target{args[1]};
    const Pinned<HostFunction> function = importFunction(internSignature(params, results), target);
    Rooted<Value> object{functionObject(function->func())};
    if (prototype.get().rawBits() != classPrototype(ClassId::Function).rawBits()) {
        runtime::rtObjectSetPrototypeOfOrdinary(object, prototype);
    }
    return object.get().rawBits();
}

uint64_t typeOfFunction(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    Rooted<Value> object{Value(self)};
    const Func* func = functionOf(object.get());
    if (!func) throwBadReceiver(ClassId::Function, "Function.type()");
    return functionType(func->signature->params, func->signature->results).rawBits();
}

constexpr Method kMethods[] = {{"type", &typeOfFunction, 0}};

}  // namespace

Value functionType(std::span<const ValType> params, std::span<const ValType> results) {
    Rooted<Value> descriptor{plainObject()};
    addTypeNames(descriptor, "parameters", params);
    addTypeNames(descriptor, "results", results);
    return descriptor.get();
}

Value tagType(std::span<const ValType> params) {
    Rooted<Value> descriptor{plainObject()};
    addTypeNames(descriptor, "parameters", params);
    return descriptor.get();
}

Value memoryType(const Limits& limits) {
    Rooted<Value> descriptor{plainObject()};
    addLimits(descriptor, limits);
    addBoolean(descriptor, "shared", limits.shared);
    return descriptor.get();
}

Value tableType(ValType element, const Limits& limits) {
    Rooted<Value> descriptor{plainObject()};
    addTypeName(descriptor, "element", element);
    addLimits(descriptor, limits);
    return descriptor.get();
}

Value globalType(ValType type, bool isMutable) {
    Rooted<Value> descriptor{plainObject()};
    addBoolean(descriptor, "mutable", isMutable);
    addTypeName(descriptor, "value", type);
    return descriptor.get();
}

std::vector<ValType> readValTypes(Rooted<Value>& descriptor, const char* name, uint32_t most,
                                  const std::string& where) {
    Rooted<Value> given{get(descriptor, name)};
    if (!given.get().isObject()) {
        rtThrowTypeError(where + ": Argument 0 must be a type with '" + name + "'");
    }
    Rooted<Value> list{listOf(given)};
    const uint32_t count = listLength(list.get());
    if (count > most) rtThrowTypeError(where + ": Argument 0 contains too many " + name);
    std::vector<ValType> types;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> string{runtime::rtValueToString(listAt(list.get(), i))};
        ValType item = ValType::Bottom;
        if (!parseValType(utf8(string.get()), item)) {
            rtThrowTypeError(where + ": Argument 0: '" + name + "' at index #" + std::to_string(i) +
                             " must be a value type");
        }
        types.push_back(item);
    }
    return types;
}

const ClassSpec& functionClass() {
    static constexpr ClassSpec kSpec{"Function", &construct, 2, kMethods, {}, {}};
    return kSpec;
}

}  // namespace bronze::wasm::api
