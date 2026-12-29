// `import(specifier, options)` that the module graph did not answer.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/host_globals.h"
#include "runtime/promise.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

Value propertyOf(Rooted<Value>& object, const char* name) {
    Rooted<Value> key{rtMakeString(name)};
    return rtGetWithReceiver(object, key, object);
}

// ECMA-262 13.3.10.2 EvaluateImportCall, steps 9 and 10: the `type` of the
// import attributes, or "" for none. Any other attribute is one this host does
// not support, which is an error, as are values that are no strings.
std::string attributeTypeOf(Rooted<Value>& options) {
    if (options.get().isUndefined()) return {};
    if (!options.get().isObject()) rtThrowTypeError("import(): the second argument must be an object");
    Rooted<Value> attributes{propertyOf(options, "with")};
    if (attributes.get().isUndefined()) return {};
    if (!attributes.get().isObject()) rtThrowTypeError("import(): `with` must be an object");
    // EnumerableOwnProperties(attributes, key+value). The built-ins are read-only.
    Value found;
    rtResolveBuiltinGlobal("Object", found);
    Rooted<Value> object{found};
    Rooted<Value> list{propertyOf(object, "entries")};
    const uint64_t argument = attributes.get().rawBits();
    list.set(Value::fromRawBits(bronze_dynamic_call(list.get().rawBits(), object.get().rawBits(), 1, &argument)));
    Rooted<Value> length{propertyOf(list, "length")};
    const uint32_t count = static_cast<uint32_t>(rtToNumber(length.get()));
    std::string type, unknown;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> entry{propertyOf(list, std::to_string(i).c_str())};
        Rooted<Value> value{propertyOf(entry, "1")};
        if (!value.get().isString()) rtThrowTypeError("import(): the value of an import attribute must be a string");
        const std::string key = rtUtf8Chars(propertyOf(entry, "0").asString<StringHeader>());
        if (key == "type") type = rtUtf8Chars(value.get().asString<StringHeader>());
        else unknown = key;
    }
    if (!unknown.empty()) rtThrowTypeError("import(): unknown import attribute '" + unknown + "'");
    return type;
}

}  // namespace

// The host answers (host_globals.h DynamicImportHost). Without one the call
// rejects — never throws, since the caller is awaiting a promise — with a
// TypeError whose text is the one the graph's own lookup tables use for a miss.
extern "C" uint64_t bronze_dynamic_import(uint64_t specifierBits, uint64_t optionsBits, uint32_t referrerKey) {
    Rooted<Value> specifier{Value::fromRawBits(specifierBits)};
    Rooted<Value> options{Value::fromRawBits(optionsBits)};
    Rooted<Value> result{Value::fromUndefined()};
    Value thrown;
    if (rtTryCatch(
            [&] {
                specifier.set(rtValueToString(specifier.get()));
                const std::string type = attributeTypeOf(options);
                const DynamicImportHost& host = rtDynamicImportHost();
                if (!host) rtThrowTypeError("Cannot resolve module");
                result.set(host(specifier.get(), rtKeyString(referrerKey), type));
            },
            thrown)) {
        Rooted<Value> reason{thrown};
        Rooted<Value> refused{rtNewPromise()};
        rtRejectPromise(refused, reason);
        return refused.get().rawBits();
    }
    return result.get().rawBits();
}

}  // namespace bronze::runtime
