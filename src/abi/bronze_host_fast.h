#pragma once

// Pure-data descriptor for compiler-aware JS <-> C++ host fast calls.
// Shared between runtime/host_fast_registry, embed/embed_fast_call,
// opt/speculate, and codegen-brass with zero circular library dependencies.

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace bronze::abi {

inline constexpr uint32_t kMaxHostFastParams = 12;

enum class HostFastType : uint8_t {
    Void = 0,
    Bool = 1,          // C ABI int32_t (0/1, matches JS ToBoolean)
    F64 = 2,           // C ABI double (matches embed_bind TypeCodec numeric fromDouble/toDouble)
    HostPtr = 3,       // C ABI void* (unwrapped HostClass* instance)
    JsValue = 4,       // C ABI uint64_t (raw NaN-boxed bronze::Value bits)
    Float32Array = 5,  // C ABI uint64_t (raw NaN-boxed Float32Array Value, noexcept leaf only)
    Int32Array = 6,    // C ABI uint64_t (raw NaN-boxed Int32Array Value, noexcept leaf only)
    Uint32Array = 7,   // C ABI uint64_t (raw NaN-boxed Uint32Array Value, noexcept leaf only)
    TypedArrayAny = 8, // C ABI uint64_t (raw NaN-boxed any TypedArray Value, noexcept leaf only)
    Float64Array = 9,  // C ABI uint64_t (raw NaN-boxed Float64Array Value, noexcept leaf only)
    Uint8Array = 10,   // C ABI uint64_t (raw NaN-boxed Uint8Array Value, noexcept leaf only)
    OptF64 = 11,       // C ABI uint64_t (guarded undefined or Number Value bits)
    OptBool = 12,      // C ABI uint64_t (raw Value bits; undefined -> nullopt, else ToBoolean)
};

inline const char* hostFastTypeName(HostFastType t) noexcept {
    switch (t) {
        case HostFastType::Void: return "void";
        case HostFastType::Bool: return "bool";
        case HostFastType::F64: return "f64";
        case HostFastType::HostPtr: return "ptr";
        case HostFastType::JsValue: return "val";
        case HostFastType::Float32Array: return "f32a";
        case HostFastType::Int32Array: return "i32a";
        case HostFastType::Uint32Array: return "u32a";
        case HostFastType::TypedArrayAny: return "taa";
        case HostFastType::Float64Array: return "f64a";
        case HostFastType::Uint8Array: return "u8a";
        case HostFastType::OptF64: return "optf64";
        case HostFastType::OptBool: return "optbool";
    }
    return "void";
}

struct HostFastDesc {
    std::string key;            // e.g. "host:SceneNode.setPosition#method"
    std::string signature;      // canonical signature e.g. "void(ptr,f64,f64,f64)[leaf]"
    std::string receiverClass;  // non-empty for HostClass members/fields
    std::array<std::string, kMaxHostFastParams> paramClasses{};
    std::array<HostFastType, kMaxHostFastParams> paramTypes{};
    uint32_t paramCount = 0;       // JS args excluding receiver
    uint32_t requiredArity = 0;    // minimum JS args required (for requiredMethod/requiredFn)
    HostFastType returnType = HostFastType::Void;
    bool hasReceiver = false;
    bool isNoexceptLeaf = false;   // eligible for SymbolRole::NoCollect
    void* fastFnPtr = nullptr;     // typed C-ABI fast thunk
    const void* genericCodePtr = nullptr;  // DirectNativeFn code stored on FunctionHeader::code
    const void* receiverBrand = nullptr;   // const embed::HostClass*
};

inline std::string formatHostFastSignature(const HostFastDesc& d) {
    std::string s = hostFastTypeName(d.returnType);
    s += '(';
    bool first = true;
    if (d.hasReceiver) {
        s += "self:";
        s += d.receiverClass;
        first = false;
    }
    for (uint32_t i = 0; i < d.paramCount; ++i) {
        if (!first) s += ',';
        first = false;
        s += hostFastTypeName(d.paramTypes[i]);
        if (d.paramTypes[i] == HostFastType::HostPtr && !d.paramClasses[i].empty()) {
            s += ':';
            s += d.paramClasses[i];
        }
    }
    s += ')';
    if (d.isNoexceptLeaf) s += "[leaf]";
    return s;
}

using HostFastLookupFn = bool (*)(std::string_view key, HostFastDesc& out);

}  // namespace bronze::abi
