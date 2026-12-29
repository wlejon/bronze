#include "runtime/eval_scope.h"

#include <cstdint>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/host_globals.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/script_scope.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

extern "C" uint64_t bronze_dynamic_call(uint64_t calleeBits, uint64_t thisBits, uint32_t argc,
                                        const uint64_t* argvBits);

namespace {

// The rooted slot of the running eval code's `caller`, which its first
// statement reads.
thread_local const Value* evalCaller = nullptr;

class CallerScope {
public:
    explicit CallerScope(const Value* caller) : outer_(evalCaller) { evalCaller = caller; }
    ~CallerScope() { evalCaller = outer_; }
    CallerScope(const CallerScope&) = delete;
    CallerScope& operator=(const CallerScope&) = delete;

private:
    const Value* outer_;
};

bool isEvalFunction(Value fn) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return false;
    return fn.asObject<FunctionHeader>()->code == rtGlobalEvalBody;
}

uint64_t directEval(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    constexpr uint32_t kOwn = 4;  // the arguments before the call's own
    RootedArgs args(argc, argv);
    if (!isEvalFunction(args[0])) {
        // The rooted slots, which stay current while the callee runs.
        static_assert(sizeof(Value) == sizeof(uint64_t));
        return bronze_dynamic_call(args[0].rawBits(), args[1].rawBits(), args.count() - kOwn,
                                   reinterpret_cast<const uint64_t*>(args.data() + kOwn));
    }
    if (!args[kOwn].isString()) return args[kOwn].rawBits();
    const CallerScope caller(args.data() + 3);
    return rtEvalSource(args[kOwn], rtUtf8Chars(args[2].asString<StringHeader>())).rawBits();
}

uint64_t callerOfEval(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return (evalCaller ? *evalCaller : Value::fromUndefined()).rawBits();
}

uint64_t propertyKeyOf(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    return bronze_to_property_key(args[0].rawBits());
}

uint64_t declareVariables(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const std::string list = rtUtf8Chars(args[1].asString<StringHeader>());
    std::vector<std::string> names;
    for (size_t at = 0; at < list.size();) {
        const size_t comma = std::min(list.find(',', at), list.size());
        names.push_back(list.substr(at, comma - at));
        at = comma + 1;
    }
    Rooted<Value> target{args[0]};
    if (target.get().isUndefined()) {
        for (const std::string& name : names) {
            if (rtScriptScopeHas(name)) {
                return rtThrowSyntaxError("Identifier '" + name + "' has already been declared").rawBits();
            }
        }
        target.set(rtGlobalThisObject());
    }
    for (const std::string& name : names) {
        Rooted<Value> key{rtMakeString(name)};
        if (bronze_has_property(key.get().rawBits(), target.get().rawBits())) continue;
        bronze_elem_set(target.get().rawBits(), key.get().rawBits(), Value::fromUndefined().rawBits(),
                        /*strict=*/true);
    }
    return Value::fromUndefined().rawBits();
}

}  // namespace

Value rtEvalSource(Value source, const std::string& scope) {
    // The compiler runs on this stack, and asks nothing of it on the way.
    constexpr size_t kCompileStackBytes = 128 * 1024;
    rtCheckNativeStack(kCompileStackBytes);
    if (const DynamicEvalHost& host = rtDynamicEvalHost()) return host(source, scope);
    return rtThrowTypeError("eval: dynamic code compilation from strings is out of scope for an AOT compiler");
}

Value rtEvalIntrinsic(const std::string& name) {
    if (name == "__bronze_direct_eval") return rtNativeFunction(directEval, 0, "__bronze_direct_eval", 4);
    if (name == "__bronze_eval_caller") return rtNativeFunction(callerOfEval, 0, "__bronze_eval_caller", 0);
    if (name == "__bronze_eval_key") return rtNativeFunction(propertyKeyOf, 1, "__bronze_eval_key", 1);
    if (name == "__bronze_eval_declare") return rtNativeFunction(declareVariables, 2, "__bronze_eval_declare", 2);
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
