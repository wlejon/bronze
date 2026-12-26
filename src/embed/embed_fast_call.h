#pragma once

// Automatic typed C-ABI fast-call sidecar thunks for `bronze::embed::bindNamespace`
// and `bronze::embed::bindClass` (embed_bind.h). Whenever a bound C++ function,
// method, getter, setter, or field uses primitive scalar / HostClass* types,
// `embed_bind.h` registers a direct typed C thunk beside the generic DirectNativeFn
// so Bronze's `.tfb` PGO AOT and Live Tier-2 JIT can bypass `Value` boxing,
// `argv` stack staging, and out-of-line `HostClass::unwrap`.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

#include "abi/bronze_abi_layout.h"
#include "abi/bronze_host_fast.h"
#include "embed/embed.h"
#include "embed/embed_bind_watch.h"
#include "embed/embed_typed_array.h"

namespace bronze::embed {

// Registers a fast C-ABI host callee in the process-wide runtime registry.
BRONZE_EMBED_API void registerHostFastCallee(const abi::HostFastDesc& desc);
BRONZE_EMBED_API bool lookupHostFastDesc(std::string_view key, abi::HostFastDesc& out);
BRONZE_EMBED_API uint64_t lookupHostBrandByName(std::string_view className);
BRONZE_EMBED_API void enterNoGcScope() noexcept;
BRONZE_EMBED_API void leaveNoGcScope() noexcept;

namespace detail {

struct NoGcGuard {
    NoGcGuard() noexcept { enterNoGcScope(); }
    ~NoGcGuard() noexcept { leaveNoGcScope(); }
    NoGcGuard(const NoGcGuard&) = delete;
    NoGcGuard& operator=(const NoGcGuard&) = delete;
};

template <typename T>
struct FnTraits;
template <typename T>
struct MemberFieldTraits;

// UB-free conversion from JS double to C++ arithmetic types, shared by both
// TypeCodec<T> (generic DirectNativeFn) and FastAbiType<T> (typed C-ABI thunk).
template <typename T>
    requires (std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
inline T fromDoubleArithmetic(double v) noexcept {
    if constexpr (std::is_floating_point_v<T>) {
        return static_cast<T>(v);
    } else {
        if (!std::isfinite(v)) return T{0};
        constexpr double kMin = static_cast<double>(std::numeric_limits<T>::min());
        constexpr double kMax = static_cast<double>(std::numeric_limits<T>::max());
        if (v <= kMin) return std::numeric_limits<T>::min();
        if (v >= kMax) return std::numeric_limits<T>::max();
        return static_cast<T>(v);
    }
}

// Maps a C++ parameter/return type to its fast C-ABI type (void / int32_t / double / uint64_t / void*).
template <typename RawT>
struct FastAbiType {
    static constexpr bool supported = false;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = false;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
};

template <>
struct FastAbiType<void> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = false;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::Void;
    using Abi = void;
};

template <>
struct FastAbiType<bool> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = false;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::Bool;
    using Abi = int32_t;
    static bool fromAbi(int32_t v) noexcept { return v != 0; }
    static int32_t toAbi(bool v) noexcept { return v ? 1 : 0; }
};

template <typename T>
    requires (std::is_arithmetic_v<T> && !std::is_same_v<T, bool> && sizeof(T) <= 8)
struct FastAbiType<T> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = false;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::F64;
    using Abi = double;
    static T fromAbi(double v) noexcept { return fromDoubleArithmetic<T>(v); }
    static double toAbi(T v) noexcept { return static_cast<double>(v); }
};

template <>
struct FastAbiType<Value> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = false;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::JsValue;
    using Abi = uint64_t;
    static Value fromAbi(uint64_t bits) noexcept { return Value::fromRawBits(bits); }
    static uint64_t toAbi(Value v) noexcept { return v.rawBits(); }
};

template <>
struct FastAbiType<std::optional<Value>> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = false;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::JsValue;
    using Abi = uint64_t;
    static std::optional<Value> fromAbi(uint64_t bits) noexcept {
        Value v = Value::fromRawBits(bits);
        return v.isUndefined() ? std::nullopt : std::optional<Value>(v);
    }
    static uint64_t toAbi(const std::optional<Value>& v) noexcept {
        return v.has_value() ? v->rawBits() : Value::fromUndefined().rawBits();
    }
};

template <>
struct FastAbiType<std::optional<bool>> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = true;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::OptBool;
    using Abi = uint64_t;
    static std::optional<bool> fromAbi(uint64_t bits) noexcept {
        Value v = Value::fromRawBits(bits);
        return v.isUndefined() ? std::nullopt : std::optional<bool>(toBool(v));
    }
};

template <typename T>
    requires (std::is_arithmetic_v<T> && !std::is_same_v<T, bool> && sizeof(T) <= 8)
struct FastAbiType<std::optional<T>> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = true;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::OptF64;
    using Abi = uint64_t;
    static std::optional<T> fromAbi(uint64_t bits) noexcept {
        Value v = Value::fromRawBits(bits);
        if (v.isUndefined()) return std::nullopt;
        double d = 0.0;
        std::memcpy(&d, &bits, sizeof(d));
        return fromDoubleArithmetic<T>(d);
    }
};

template <typename ListT, typename ElemPtrT, abi::HostFastType FastKind>
struct FastTypedListAbi {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = true;
    static constexpr bool paramOnly = true;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = FastKind;
    using Abi = uint64_t;

    static ListT fromAbi(uint64_t rawBits) noexcept {
        if ((rawBits >> BRONZE_ABI_VALUE_TAG_SHIFT) != BRONZE_ABI_TAG_OBJECT) return {};
        const auto* hdr = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(rawBits & BRONZE_ABI_VALUE_PAYLOAD_MASK));
        uint32_t len = 0;
        uint64_t ptrBits = 0;
        std::memcpy(&len, hdr + BRONZE_ABI_TA_LENGTH_OFFSET, sizeof(len));
        std::memcpy(&ptrBits, hdr + BRONZE_ABI_TA_DATAPTR_OFFSET, sizeof(ptrBits));
        if (ptrBits == 0) return {};
        return ListT{reinterpret_cast<ElemPtrT>(static_cast<uintptr_t>(ptrBits)),
                     static_cast<size_t>(len)};
    }
};

template <>
struct FastAbiType<Float32List> : FastTypedListAbi<Float32List, const float*, abi::HostFastType::Float32Array> {};

template <>
struct FastAbiType<Float64List> : FastTypedListAbi<Float64List, const double*, abi::HostFastType::Float64Array> {};

template <>
struct FastAbiType<Int32List> : FastTypedListAbi<Int32List, const int32_t*, abi::HostFastType::Int32Array> {};

template <>
struct FastAbiType<Uint32List> : FastTypedListAbi<Uint32List, const uint32_t*, abi::HostFastType::Uint32Array> {};

template <>
struct FastAbiType<Uint8List> : FastTypedListAbi<Uint8List, const uint8_t*, abi::HostFastType::Uint8Array> {};

template <>
struct FastAbiType<MutableFloat32List>
    : FastTypedListAbi<MutableFloat32List, float*, abi::HostFastType::Float32Array> {};

template <>
struct FastAbiType<MutableFloat64List>
    : FastTypedListAbi<MutableFloat64List, double*, abi::HostFastType::Float64Array> {};

template <>
struct FastAbiType<MutableInt32List>
    : FastTypedListAbi<MutableInt32List, int32_t*, abi::HostFastType::Int32Array> {};

template <>
struct FastAbiType<MutableUint32List>
    : FastTypedListAbi<MutableUint32List, uint32_t*, abi::HostFastType::Uint32Array> {};

template <>
struct FastAbiType<MutableUint8List>
    : FastTypedListAbi<MutableUint8List, uint8_t*, abi::HostFastType::Uint8Array> {};

template <typename ViewT, typename BytePtrT>
struct FastBufferViewAbi {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = true;
    static constexpr bool paramOnly = true;
    static constexpr const char* paramClassName() noexcept { return nullptr; }
    static constexpr abi::HostFastType kind = abi::HostFastType::TypedArrayAny;
    using Abi = uint64_t;

    static ViewT fromAbi(uint64_t rawBits) noexcept {
        if ((rawBits >> BRONZE_ABI_VALUE_TAG_SHIFT) != BRONZE_ABI_TAG_OBJECT) return {};
        const auto* hdr = reinterpret_cast<const uint8_t*>(
            static_cast<uintptr_t>(rawBits & BRONZE_ABI_VALUE_PAYLOAD_MASK));
        uint32_t len = 0;
        uint32_t elemKind = 0;
        uint64_t ptrBits = 0;
        std::memcpy(&len, hdr + BRONZE_ABI_TA_LENGTH_OFFSET, sizeof(len));
        std::memcpy(&elemKind, hdr + BRONZE_ABI_TA_KIND_OFFSET, sizeof(elemKind));
        std::memcpy(&ptrBits, hdr + BRONZE_ABI_TA_DATAPTR_OFFSET, sizeof(ptrBits));
        if (ptrBits == 0) return {};
        static constexpr uint8_t kElemShift[12] = {0, 0, 0, 1, 1, 2, 2, 2, 3, 1, 3, 3};
        const uint32_t bpe = 1u << (elemKind < 12 ? kElemShift[elemKind] : 0u);
        return ViewT{reinterpret_cast<BytePtrT>(static_cast<uintptr_t>(ptrBits)),
                     static_cast<size_t>(len) * static_cast<size_t>(bpe), bpe};
    }
};

template <>
struct FastAbiType<BufferView> : FastBufferViewAbi<BufferView, const uint8_t*> {};

template <>
struct FastAbiType<MutableBufferView> : FastBufferViewAbi<MutableBufferView, uint8_t*> {};

/// Whether a parameter is raw memory of the collected heap (a typed list, a
/// buffer view), which only a function that never collects may be handed.
template <typename Params>
inline constexpr bool kTakesHeapMemory = false;
template <typename... Args>
inline constexpr bool kTakesHeapMemory<std::tuple<Args...>> =
    (FastAbiType<std::remove_cvref_t<Args>>::requiresNoexceptLeaf || ...);

// A fast callee may only be tagged SymbolRole::NoCollect (omitting JIT GC stack
// maps at its call site) if it is noexcept, returns no JS Value and takes none,
// since one might allocate, or tell of options left unread. One that takes heap
// memory has promised not to collect whatever else it takes (gl.uniform4fv's
// location is a Value): it is a leaf, not watched, and held to it by NoGcGuard.
template <typename Params, typename R, bool IsNoexcept>
inline constexpr bool kIsNoCollectLeaf =
    IsNoexcept && !kIsValueArg<R> && (!kTakesValue<Params> || kTakesHeapMemory<Params>);

template <typename Tuple, bool IsNoexcept>
struct FastParamsSupported;

template <typename... Args, bool IsNoexcept>
struct FastParamsSupported<std::tuple<Args...>, IsNoexcept> {
    static constexpr bool value =
        (sizeof...(Args) <= abi::kMaxHostFastParams) &&
        ((FastAbiType<std::remove_cvref_t<Args>>::supported &&
          (!std::is_reference_v<Args> || !kIsValueArg<Args>) &&
          (!FastAbiType<std::remove_cvref_t<Args>>::requiresNoexceptLeaf || IsNoexcept)) && ...);
};

template <bool IsNoexcept, typename R, typename Fn>
auto invokeFastGuarded(Fn&& fn) -> typename FastAbiType<R>::Abi {
    if constexpr (IsNoexcept) {
        if constexpr (std::is_void_v<R>) {
            std::forward<Fn>(fn)();
            return;
        } else {
            return FastAbiType<R>::toAbi(std::forward<Fn>(fn)());
        }
    } else {
        bool oom = false;
        std::string* failure = nullptr;
        try {
            if constexpr (std::is_void_v<R>) {
                std::forward<Fn>(fn)();
                return;
            } else {
                return FastAbiType<R>::toAbi(std::forward<Fn>(fn)());
            }
        } catch (const std::bad_alloc&) {
            oom = true;
        } catch (const std::exception& e) {
            const char* w = e.what();
            failure = new std::string((w && *w) ? w : "a native call failed");
        }
        if (oom) throwOutOfMemory();
        std::string msg;
        if (failure) {
            msg = std::move(*failure);
            delete failure;
        }
        throwError(msg);
    }
}

template <typename Param, typename Abi>
Value asWatched(Abi bits) {
    if constexpr (kIsValueArg<Param>) return Value::fromRawBits(bits);
    else return Value::fromUndefined();
}

/// A typed call, watched for options it leaves unread when it takes a Value.
template <auto Fn, typename R, typename Call, typename... Params, typename... Abi>
decltype(auto) watchFast(Call& call, std::tuple<Params...>*, [[maybe_unused]] Abi... args) {
    if constexpr (!kTakesValue<std::tuple<Params...>> || !(std::is_void_v<R> || std::is_default_constructible_v<R>)) {
        return call();
    } else {
        // A word for each argument: only Value/optional<Value> parameters carry JS bits.
        const Value given[] = {asWatched<Params>(args)...};
        return watchBound<Fn>(given, [&]() -> R { return call(); });
    }
}

template <auto FnPtr, typename ParamsTuple>
struct FastFreeThunkBuilder;

template <auto FnPtr, typename... Args>
struct FastFreeThunkBuilder<FnPtr, std::tuple<Args...>> {
    using Traits = FnTraits<decltype(FnPtr)>;
    using R = std::remove_cvref_t<typename Traits::Return>;
    using RetAbi = typename FastAbiType<R>::Abi;
    static constexpr bool kNoCollect = kIsNoCollectLeaf<std::tuple<Args...>, R, Traits::isNoexcept>;

    static RetAbi thunk(typename FastAbiType<std::remove_cvref_t<Args>>::Abi... args) {
        return invokeFastGuarded<Traits::isNoexcept, R>([&]() -> decltype(auto) {
            if constexpr (kNoCollect) {
                NoGcGuard guard;
                return std::invoke(FnPtr, FastAbiType<std::remove_cvref_t<Args>>::fromAbi(args)...);
            } else {
                // std::invoke, not FnPtr(...): MSVC rejects a call through a
                // function-pointer template parameter inside this lambda (C2102).
                const auto call = [&]() -> decltype(auto) {
                    return std::invoke(FnPtr, FastAbiType<std::remove_cvref_t<Args>>::fromAbi(args)...);
                };
                return watchFast<FnPtr, R>(call, static_cast<std::tuple<Args...>*>(nullptr), args...);
            }
        });
    }
};

template <typename T, auto MethodPtr, typename ParamsTuple>
struct FastMethodThunkBuilder;

template <typename T, auto MethodPtr, typename... Args>
struct FastMethodThunkBuilder<T, MethodPtr, std::tuple<Args...>> {
    using Traits = FnTraits<decltype(MethodPtr)>;
    using R = std::remove_cvref_t<typename Traits::Return>;
    using RetAbi = typename FastAbiType<R>::Abi;
    static constexpr bool kNoCollect = kIsNoCollectLeaf<std::tuple<Args...>, R, Traits::isNoexcept>;

    static RetAbi thunk(void* selfRaw, typename FastAbiType<std::remove_cvref_t<Args>>::Abi... args) {
        auto* self = static_cast<typename Traits::Class*>(static_cast<T*>(selfRaw));
        return invokeFastGuarded<Traits::isNoexcept, R>([&]() -> decltype(auto) {
            if constexpr (kNoCollect) {
                NoGcGuard guard;
                return std::invoke(MethodPtr, self, FastAbiType<std::remove_cvref_t<Args>>::fromAbi(args)...);
            } else {
                const auto call = [&]() -> decltype(auto) {
                    return std::invoke(MethodPtr, self, FastAbiType<std::remove_cvref_t<Args>>::fromAbi(args)...);
                };
                return watchFast<MethodPtr, R>(call, static_cast<std::tuple<Args...>*>(nullptr), args...);
            }
        });
    }
};

template <typename T, auto FieldPtr>
struct FastFieldThunks {
    using M = std::remove_cvref_t<typename MemberFieldTraits<decltype(FieldPtr)>::Value>;
    using Abi = typename FastAbiType<M>::Abi;

    static Abi get(void* selfRaw) noexcept {
        NoGcGuard guard;
        return FastAbiType<M>::toAbi(static_cast<T*>(selfRaw)->*FieldPtr);
    }
    static void set(void* selfRaw, Abi v) noexcept {
        NoGcGuard guard;
        static_cast<T*>(selfRaw)->*FieldPtr = FastAbiType<M>::fromAbi(v);
    }
};

template <typename... Args>
void fillFastParamTypes(abi::HostFastDesc& desc, std::tuple<Args...>*) {
    desc.paramCount = static_cast<uint32_t>(sizeof...(Args));
    if constexpr (sizeof...(Args) > 0) {
        uint32_t idx = 0;
        (([&] {
             using Decayed = std::remove_cvref_t<Args>;
             desc.paramTypes[idx] = FastAbiType<Decayed>::kind;
             if constexpr (FastAbiType<Decayed>::kind == abi::HostFastType::HostPtr) {
                 if (const char* cname = FastAbiType<Decayed>::paramClassName(); cname && *cname) {
                     desc.paramClasses[idx] = cname;
                 }
             }
             ++idx;
         })(),
         ...);
    }
}

template <auto FnPtr, bool RequireAllArgs>
void tryRegisterFastFree(std::string_view nsName, const char* memberName, const char* kindTag,
                         DirectNativeFn genericCode) {
    if (nsName.empty() || !memberName || !*memberName || hostMethodWrapper() != nullptr) return;
    using Traits = FnTraits<decltype(FnPtr)>;
    using R = std::remove_cvref_t<typename Traits::Return>;
    using Params = typename Traits::Params;
    constexpr bool kNoCollect = kIsNoCollectLeaf<Params, R, Traits::isNoexcept>;
    if constexpr (FastAbiType<R>::supported && !FastAbiType<R>::requiresNoexceptLeaf &&
                  !FastAbiType<R>::paramOnly && FastParamsSupported<Params, kNoCollect>::value) {
        abi::HostFastDesc desc;
        desc.key = std::string("host:") + std::string(nsName) + "." + memberName + "#" + kindTag;
        desc.hasReceiver = false;
        desc.returnType = FastAbiType<R>::kind;
        fillFastParamTypes(desc, static_cast<Params*>(nullptr));
        for (uint32_t i = 0; i < desc.paramCount; ++i) {
            if (desc.paramTypes[i] == abi::HostFastType::HostPtr && desc.paramClasses[i].empty()) return;
        }
        desc.requiredArity = RequireAllArgs ? desc.paramCount : 0;
        desc.isNoexceptLeaf = kNoCollect;
        desc.fastFnPtr = reinterpret_cast<void*>(&FastFreeThunkBuilder<FnPtr, Params>::thunk);
        desc.genericCodePtr = reinterpret_cast<const void*>(genericCode);
        desc.signature = abi::formatHostFastSignature(desc);
        registerHostFastCallee(desc);
    }
}

template <typename T, auto MethodPtr, bool RequireAllArgs>
void tryRegisterFastMethod(const HostClass& hc, const char* className, const char* memberName,
                           const char* kindTag, DirectNativeFn genericCode) {
    if (!className || !*className || !memberName || !*memberName || hostMethodWrapper() != nullptr) return;
    using Traits = FnTraits<decltype(MethodPtr)>;
    using R = std::remove_cvref_t<typename Traits::Return>;
    using Params = typename Traits::Params;
    constexpr bool kNoCollect = kIsNoCollectLeaf<Params, R, Traits::isNoexcept>;
    if constexpr (FastAbiType<R>::supported && !FastAbiType<R>::requiresNoexceptLeaf &&
                  !FastAbiType<R>::paramOnly && FastParamsSupported<Params, kNoCollect>::value) {
        abi::HostFastDesc desc;
        desc.key = std::string("host:") + className + "." + memberName + "#" + kindTag;
        desc.receiverClass = className;
        desc.hasReceiver = true;
        desc.receiverBrand = &hc;
        desc.returnType = FastAbiType<R>::kind;
        fillFastParamTypes(desc, static_cast<Params*>(nullptr));
        for (uint32_t i = 0; i < desc.paramCount; ++i) {
            if (desc.paramTypes[i] == abi::HostFastType::HostPtr && desc.paramClasses[i].empty()) return;
        }
        desc.requiredArity = RequireAllArgs ? desc.paramCount : 0;
        desc.isNoexceptLeaf = kNoCollect;
        desc.fastFnPtr = reinterpret_cast<void*>(&FastMethodThunkBuilder<T, MethodPtr, Params>::thunk);
        desc.genericCodePtr = reinterpret_cast<const void*>(genericCode);
        desc.signature = abi::formatHostFastSignature(desc);
        registerHostFastCallee(desc);
    }
}

template <typename T, auto FieldPtr>
void tryRegisterFastField(const HostClass& hc, const char* className, const char* memberName,
                          DirectNativeFn getCode, DirectNativeFn setCode) {
    if (!className || !*className || !memberName || !*memberName || hostMethodWrapper() != nullptr) return;
    using M = std::remove_cvref_t<typename MemberFieldTraits<decltype(FieldPtr)>::Value>;
    if constexpr (FastAbiType<M>::supported && !FastAbiType<M>::requiresNoexceptLeaf &&
                  !FastAbiType<M>::paramOnly) {
        if (getCode) {
            abi::HostFastDesc g;
            g.key = std::string("host:") + className + "." + memberName + "#get";
            g.receiverClass = className;
            g.hasReceiver = true;
            g.receiverBrand = &hc;
            g.returnType = FastAbiType<M>::kind;
            g.paramCount = 0;
            g.isNoexceptLeaf = true;
            g.fastFnPtr = reinterpret_cast<void*>(&FastFieldThunks<T, FieldPtr>::get);
            g.genericCodePtr = reinterpret_cast<const void*>(getCode);
            g.signature = abi::formatHostFastSignature(g);
            registerHostFastCallee(g);
        }
        if (setCode) {
            abi::HostFastDesc s;
            s.key = std::string("host:") + className + "." + memberName + "#set";
            s.receiverClass = className;
            s.hasReceiver = true;
            s.receiverBrand = &hc;
            s.returnType = abi::HostFastType::Void;
            s.paramCount = 1;
            s.paramTypes[0] = FastAbiType<M>::kind;
            s.isNoexceptLeaf = true;
            s.fastFnPtr = reinterpret_cast<void*>(&FastFieldThunks<T, FieldPtr>::set);
            s.genericCodePtr = reinterpret_cast<const void*>(setCode);
            s.signature = abi::formatHostFastSignature(s);
            registerHostFastCallee(s);
        }
    }
}

}  // namespace detail

}  // namespace bronze::embed
