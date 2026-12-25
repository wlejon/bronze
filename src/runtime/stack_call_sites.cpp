#include "runtime/stack_call_sites.h"

#include <iterator>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/lockdown.h"
#include "runtime/object.h"
#include "runtime/property_key.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/symbol.h"
#include "runtime/tls_block.h"

namespace bronze::runtime {

namespace {

// What a call site answers, in the order its record (an array) holds it.
enum Field : uint32_t {
    kThis,
    kTypeName,
    kFunction,
    kFunctionName,
    kMethodName,
    kFileName,
    kLineNumber,
    kColumnNumber,
    kEvalOrigin,
    kIsToplevel,
    kIsEval,
    kIsNative,
    kIsConstructor,
    kIsAsync,
    kIsPromiseAll,
    kPromiseIndex,
    kScriptName,
    kText,
    kFieldCount
};

struct CallSites {
    Shape* shape = nullptr;
    Value prototype = Value::fromUndefined();
    // The key of a site's record.
    Value record = Value::fromUndefined();
};
thread_local CallSites t_sites;
thread_local bool t_preparing = false;

template <uint32_t F>
uint64_t siteField(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> record{Value::fromUndefined()};
    if (self.get().isObject()) {
        record.set(Value(bronze_elem_get(self.get().rawBits(), t_sites.record.rawBits())));
    }
    if (!record.get().isObject()) return rtThrowTypeError("not a CallSite").rawBits();
    return bronze_elem_get(record.get().rawBits(), Value::fromDouble(F).rawBits());
}

const NativeMethod kMethods[] = {
    {"getThis", siteField<kThis>, 0, 0},
    {"getTypeName", siteField<kTypeName>, 0, 0},
    {"getFunction", siteField<kFunction>, 0, 0},
    {"getFunctionName", siteField<kFunctionName>, 0, 0},
    {"getMethodName", siteField<kMethodName>, 0, 0},
    {"getFileName", siteField<kFileName>, 0, 0},
    {"getLineNumber", siteField<kLineNumber>, 0, 0},
    {"getColumnNumber", siteField<kColumnNumber>, 0, 0},
    {"getEvalOrigin", siteField<kEvalOrigin>, 0, 0},
    {"isToplevel", siteField<kIsToplevel>, 0, 0},
    {"isEval", siteField<kIsEval>, 0, 0},
    {"isNative", siteField<kIsNative>, 0, 0},
    {"isConstructor", siteField<kIsConstructor>, 0, 0},
    {"isAsync", siteField<kIsAsync>, 0, 0},
    {"isPromiseAll", siteField<kIsPromiseAll>, 0, 0},
    {"getPromiseIndex", siteField<kPromiseIndex>, 0, 0},
    {"getScriptNameOrSourceURL", siteField<kScriptName>, 0, 0},
    {"toString", siteField<kText>, 0, 0},
};

void ensureCallSites() {
    if (t_sites.shape) return;
    Rooted<Value> objectProto{rtObjectPrototype()};
    Rooted<Value> proto{Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(objectProto.get())))};
    rtDefineMethods(proto, kMethods, std::size(kMethods));
    Rooted<Value> record{rtMakeSymbol(Value::fromUndefined())};
    rtHardenGraph(proto.get());
    t_sites.prototype = proto.get();
    t_sites.record = record.get();
    rtHeap().add_permanent_root(&t_sites.prototype);
    rtHeap().add_permanent_root(&t_sites.record);
    t_sites.shape = rtNewRootShape(proto.get());
}

Value textOrNull(const std::string& text) { return text.empty() ? Value::fromNull() : rtMakeString(text); }

Value fieldOf(const StackSite& site, uint32_t field) {
    // "Type.method" is a method's; a function's name has no dot.
    const size_t dot = site.constructs ? std::string::npos : site.function.rfind('.');
    const bool method = dot != std::string::npos;
    switch (field) {
        case kThis:
        case kFunction:
        case kEvalOrigin: return Value::fromUndefined();
        case kTypeName:
            if (site.constructs) return textOrNull(site.function);
            return method ? textOrNull(site.function.substr(0, dot)) : Value::fromNull();
        case kFunctionName: return textOrNull(method ? site.function.substr(dot + 1) : site.function);
        case kMethodName: return method ? textOrNull(site.function.substr(dot + 1)) : Value::fromNull();
        case kFileName:
        case kScriptName: return textOrNull(site.file);
        case kLineNumber: return site.line ? Value::fromDouble(site.line) : Value::fromNull();
        case kColumnNumber: return site.col ? Value::fromDouble(site.col) : Value::fromNull();
        case kIsToplevel: return Value::fromBool(!method && !site.constructs);
        case kIsConstructor: return Value::fromBool(site.constructs);
        case kIsAsync: return Value::fromBool(site.async);
        case kPromiseIndex: return Value::fromNull();
        case kText: return rtMakeString(site.text);
        default: return Value::fromBool(false);
    }
}

Value newCallSite(const StackSite& site) {
    Rooted<Value> record{Value(bronze_create_array(0))};
    for (uint32_t field = 0; field < kFieldCount; ++field) {
        Rooted<Value> value{fieldOf(site, field)};
        bronze_array_append(record.get().rawBits(), value.get().rawBits());
    }
    Rooted<Value> self{Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), t_sites.shape))};
    Rooted<Value> key{t_sites.record};
    self.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, record, /*ic=*/nullptr,
                                                 /*enumerable=*/false, /*defineOwn=*/true);
    return self.get();
}

}  // namespace

Value rtStackPreparer() {
    if (t_preparing || !rtIntrinsicAdditionsAny()) return Value::fromUndefined();
    // An overflow's RangeError is made below the limit, where no JS can run.
    const char here = 0;
    if (const uintptr_t limit = rtStackLimit(); limit != 0 && reinterpret_cast<uintptr_t>(&here) < limit) {
        return Value::fromUndefined();
    }
    Rooted<Value> error{rtErrorConstructor("Error")};
    if (!error.get().isObject()) return Value::fromUndefined();
    Rooted<Value> key{rtMakeString("prepareStackTrace")};
    Value found = Value::fromUndefined();
    if (!rtIntrinsicAdditionAt(error.get().asObject<ObjectHeader>(), PropertyKey::fromValue(key.get()), found)) {
        return Value::fromUndefined();
    }
    return rtIsCallableValue(found) ? found : Value::fromUndefined();
}

bool rtPrepareStack(Rooted<Value>& prepare, Rooted<Value>& error, const std::vector<StackSite>& sites,
                    Rooted<Value>& stack) {
    t_preparing = true;
    struct Reset {
        ~Reset() { t_preparing = false; }
    } reset;
    Value thrown;
    return !rtTryCatch(
        [&] {
            ensureCallSites();
            Rooted<Value> list{Value(bronze_create_array(0))};
            for (const StackSite& site : sites) {
                Rooted<Value> one{newCallSite(site)};
                bronze_array_append(list.get().rawBits(), one.get().rawBits());
            }
            Rooted<Value> receiver{rtErrorConstructor("Error")};
            const uint64_t args[2] = {error.get().rawBits(), list.get().rawBits()};
            stack.set(Value(bronze_dynamic_call(prepare.get().rawBits(), receiver.get().rawBits(), 2, args)));
        },
        thrown);
}

}  // namespace bronze::runtime
