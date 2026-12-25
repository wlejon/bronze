#include "runtime/function_naming.h"

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"

namespace bronze::runtime {

namespace {

uint64_t nameFunction(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    // A number names as its text; an object's text would be user code, which
    // the definition that follows runs once.
    Rooted<Value> key{args[1]};
    if (!key.get().isObject() && !key.get().isSymbol()) key.set(rtValueToString(key.get()));
    rtNameFunctionByKey(args[0], key.get(), nullptr);
    return Value::fromUndefined().rawBits();
}

}  // namespace

void rtNameFunctionByKey(Value fn, Value key, const char* prefix) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return;
    std::string name;
    if (key.isSymbol()) {
        const StringHeader* desc = key.asSymbol<SymbolHeader>()->description;
        if (desc) name = "[" + rtUtf8Chars(desc) + "]";
    } else if (key.isString()) {
        name = rtUtf8Chars(key.asString<StringHeader>());
    } else {
        return;
    }
    if (prefix) name = std::string(prefix) + " " + name;
    Rooted<Value> fnRoot{fn};
    Rooted<Value> nameVal{rtMakeString(name)};
    fnRoot.get().asObject<FunctionHeader>()->name =
        StringHeader::internToArena(rtArena(), nameVal.get().asString<StringHeader>());
}

Value rtFunctionNamingIntrinsic(const std::string& name) {
    if (name == "__bronze_name_function") return rtNativeFunction(nameFunction, 2, "__bronze_name_function", 2);
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
