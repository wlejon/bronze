#include "runtime/with_scope.h"

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

bool hasBinding(Rooted<Value>& object, Rooted<Value>& name) {
    if (!bronze_has_property(name.get().rawBits(), object.get().rawBits())) return false;
    Rooted<Value> key{Value::fromSymbol(rtSymbolUnscopables())};
    Rooted<Value> hidden{Value(bronze_elem_get(object.get().rawBits(), key.get().rawBits()))};
    if (!hidden.get().isObject()) return true;
    return !bronze_truthy(bronze_elem_get(hidden.get().rawBits(), name.get().rawBits()));
}

uint64_t withObject(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (args[0].isUndefined() || args[0].isNull()) {
        return rtThrowTypeError("Cannot convert undefined or null to object").rawBits();
    }
    return rtToObject(args[0]).rawBits();
}

uint64_t withHas(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> object{args[0]};
    Rooted<Value> name{args[1]};
    return Value::fromBool(hasBinding(object, name)).rawBits();
}

uint64_t withFind(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> name{args[0]};
    for (uint32_t i = 1; i < args.count(); ++i) {
        Rooted<Value> object{args[i]};
        if (hasBinding(object, name)) return object.get().rawBits();
    }
    return Value::fromUndefined().rawBits();
}

uint64_t withKept(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!bronze_has_property(args[1].rawBits(), args[0].rawBits())) {
        return rtThrowReferenceError(rtUtf8Chars(args[1].asString<StringHeader>()) + " is not defined").rawBits();
    }
    return args[0].rawBits();
}

uint64_t withBind(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (args[0].isUndefined() || !rtIsCallableValue(args[1])) return args[1].rawBits();
    const uint64_t self = args[0].rawBits();
    return rtFunctionBindBuiltin(0, args[1].rawBits(), 1, &self);
}

}  // namespace

Value rtWithIntrinsic(const std::string& name) {
    if (name == "__bronze_with_object") return rtNativeFunction(withObject, 1, "__bronze_with_object", 1);
    if (name == "__bronze_with_has") return rtNativeFunction(withHas, 2, "__bronze_with_has", 2);
    if (name == "__bronze_with_find") return rtNativeFunction(withFind, 0, "__bronze_with_find", 2);
    if (name == "__bronze_with_kept") return rtNativeFunction(withKept, 2, "__bronze_with_kept", 2);
    if (name == "__bronze_with_bind") return rtNativeFunction(withBind, 2, "__bronze_with_bind", 2);
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
