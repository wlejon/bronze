#pragma once

// Zero-glue C++20 bindings over bronze::embed.
//
// Binds C++ classes, struct fields, methods, getters/setters, and namespace
// functions directly to bronze's env-free DirectNativeFn calling convention,
// deducing parameter/return codecs and signatures from C++ member and function
// pointers at compile time with zero codegen and zero JS wrapper boilerplate.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_bind_watch.h"
#include "embed/embed_fast_call.h"
#include "embed/embed_host_class.h"
#include "embed/embed_object_builder.h"
#include "embed/embed_typed_array.h"

namespace bronze::embed {

// ---- class traits & ownership markers --------------------------------------

template <typename T>
struct ClassTraits;

#define BRONZE_DECLARE_CLASS_TRAITS(Type, HostClassExpr, JsNameLiteral) \
    template <>                                                         \
    struct bronze::embed::ClassTraits<Type> {                           \
        static bronze::embed::HostClass& hostClass() {                  \
            return (HostClassExpr);                                     \
        }                                                               \
        static constexpr const char* jsName = (JsNameLiteral);          \
    }

template <typename T>
concept HasClassTraits = requires {
    { ClassTraits<std::remove_cv_t<T>>::hostClass() } -> std::same_as<HostClass&>;
    { ClassTraits<std::remove_cv_t<T>>::jsName } -> std::convertible_to<const char*>;
};

// Non-owning pointer return wrapper (raw T* return is rejected at compile time
// so ownership is always explicit: std::unique_ptr<T> or Borrowed<T>).
template <typename T>
struct Borrowed {
    T* ptr = nullptr;
};

// Nullable bound-class parameter wrapper (accepts null/undefined as nullptr).
template <typename T>
struct Nullable {
    T* ptr = nullptr;
    explicit operator bool() const noexcept { return ptr != nullptr; }
    T* get() const noexcept { return ptr; }
};

namespace detail {

template <typename T>
struct IsOptional : std::false_type {};
template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {};
template <typename T>
inline constexpr bool kIsOptional = IsOptional<std::remove_cvref_t<T>>::value;

template <typename Elem>
struct TypedArrayElementKind;
template <> struct TypedArrayElementKind<int8_t>   { static constexpr ElementKind value = elements::Int8; };
template <> struct TypedArrayElementKind<uint8_t>  { static constexpr ElementKind value = elements::Uint8; };
template <> struct TypedArrayElementKind<int16_t>  { static constexpr ElementKind value = elements::Int16; };
template <> struct TypedArrayElementKind<uint16_t> { static constexpr ElementKind value = elements::Uint16; };
template <> struct TypedArrayElementKind<int32_t>  { static constexpr ElementKind value = elements::Int32; };
template <> struct TypedArrayElementKind<uint32_t> { static constexpr ElementKind value = elements::Uint32; };
template <> struct TypedArrayElementKind<float>    { static constexpr ElementKind value = elements::Float32; };
template <> struct TypedArrayElementKind<double>   { static constexpr ElementKind value = elements::Float64; };

template <typename T>
struct IsTypedArraySpan : std::false_type {};
template <typename Elem>
    requires requires { TypedArrayElementKind<std::remove_const_t<Elem>>::value; }
struct IsTypedArraySpan<std::span<const Elem>> : std::true_type {};

template <typename T>
struct DependentFalse : std::false_type {};

template <typename C>
    requires HasClassTraits<C>
struct FastAbiType<C*> {
    static constexpr bool supported = true;
    static constexpr bool requiresNoexceptLeaf = false;
    static constexpr bool paramOnly = true;
    static constexpr const char* paramClassName() noexcept {
        return ClassTraits<std::remove_cv_t<C>>::jsName;
    }
    static constexpr abi::HostFastType kind = abi::HostFastType::HostPtr;
    using Abi = void*;
    static C* fromAbi(void* p) noexcept { return static_cast<C*>(p); }
};

// ---- TypeCodec<T> & ArgStorage<T> ------------------------------------------

template <typename T, typename Enable = void>
struct TypeCodec;

template <>
struct TypeCodec<bool> {
    static bool fromJs(Value v) { return toBool(v); }
    static Value toJs(bool b) { return fromBool(b); }
};

template <typename T>
    requires (std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
struct TypeCodec<T> {
    static T fromJs(Value v) { return fromDoubleArithmetic<T>(toDouble(v)); }
    static Value toJs(T x) { return fromDouble(static_cast<double>(x)); }
};

template <>
struct TypeCodec<std::string> {
    static std::string fromJs(Value v) {
        if (isSymbol(v)) throwTypeError("Cannot convert a Symbol value to a string");
        if (isObject(v)) throwTypeError("Cannot convert an object to a string");
        return toUtf8(v);
    }
    static Value toJs(const std::string& s) { return fromUtf8(s); }
};

template <>
struct TypeCodec<std::string_view> {
    static Value toJs(std::string_view sv) { return fromUtf8(sv); }
};

template <>
struct TypeCodec<const char*> {
    static Value toJs(const char* s) { return s ? fromUtf8(s) : null(); }
};

template <>
struct TypeCodec<Value> {
    static Value fromJs(Value v) { return v; }
    static Value toJs(Value v) { return v; }
};

template <typename U>
struct TypeCodec<std::optional<U>> {
    static std::optional<U> fromJs(Value v) {
        if (isUndefined(v)) return std::nullopt;
        return TypeCodec<std::remove_cvref_t<U>>::fromJs(v);
    }
    static Value toJs(const std::optional<U>& opt) {
        if (!opt.has_value()) return null();
        return TypeCodec<std::remove_cvref_t<U>>::toJs(*opt);
    }
};

template <typename C>
    requires HasClassTraits<C>
struct TypeCodec<C*> {
    static C* fromJs(Value v) {
        void* p = ClassTraits<std::remove_cv_t<C>>::hostClass().unwrap(v);
        if (!p) {
            throwTypeError(std::string("Expected ") + ClassTraits<std::remove_cv_t<C>>::jsName);
        }
        return static_cast<C*>(p);
    }
    // Returning raw C* is disallowed to prevent silent ownership mistakes.
    static Value toJs(C*) {
        static_assert(DependentFalse<C>::value,
                      "Return std::unique_ptr<T> (owned) or Borrowed<T> (non-owning) instead of raw T*");
        return undefined();
    }
};

template <typename C>
    requires HasClassTraits<C>
struct TypeCodec<std::optional<C*>> {
    static std::optional<C*> fromJs(Value v) {
        if (isUndefined(v) || isNull(v)) return std::nullopt;
        return TypeCodec<C*>::fromJs(v);
    }
};

template <typename C>
    requires HasClassTraits<C>
struct TypeCodec<Nullable<C>> {
    static Nullable<C> fromJs(Value v) {
        if (isUndefined(v) || isNull(v)) return Nullable<C>{nullptr};
        return Nullable<C>{TypeCodec<C*>::fromJs(v)};
    }
};

template <typename C>
    requires HasClassTraits<C>
struct TypeCodec<std::unique_ptr<C>> {
    static Value toJs(std::unique_ptr<C> ptr) {
        if (!ptr) return null();
        return ClassTraits<std::remove_cv_t<C>>::hostClass().createInstance(std::move(ptr));
    }
};

template <typename C>
    requires HasClassTraits<C>
struct TypeCodec<Borrowed<C>> {
    static Value toJs(Borrowed<C> b) {
        if (!b.ptr) return null();
        return ClassTraits<std::remove_cv_t<C>>::hostClass().make(
            const_cast<void*>(static_cast<const void*>(b.ptr)), nullptr);
    }
};

// Stack-lived storage for decoded arguments. Performing allocating conversions
// (such as toUtf8) during tuple construction while keeping TypedArray Values on
// the stack until get() ensures no moving GC can invalidate span data pointers.
template <typename Param>
struct ArgStorage {
    using Decayed = std::remove_cvref_t<Param>;
    Decayed val;

    explicit ArgStorage(Value v) : val(TypeCodec<Decayed>::fromJs(v)) {}
    Param get() { return val; }
};

template <>
struct ArgStorage<std::string_view> {
    std::string buf;

    explicit ArgStorage(Value v) : buf(TypeCodec<std::string>::fromJs(v)) {}
    std::string_view get() const noexcept { return buf; }
};

template <>
struct ArgStorage<const char*> {
    std::string buf;

    explicit ArgStorage(Value v) : buf(TypeCodec<std::string>::fromJs(v)) {}
    const char* get() const noexcept { return buf.c_str(); }
};

template <typename Elem>
    requires requires { TypedArrayElementKind<std::remove_const_t<Elem>>::value; }
struct ArgStorage<std::span<const Elem>> {
    Value arrVal;

    explicit ArgStorage(Value v) : arrVal(v) {
        TypedArrayInfo info = typedArrayInfo(v);
        if (!info.data || info.elementKind != TypedArrayElementKind<std::remove_const_t<Elem>>::value) {
            throwTypeError("Invalid TypedArray argument");
        }
    }
    std::span<const Elem> get() const noexcept {
        TypedArrayInfo info = typedArrayInfo(arrVal);
        return std::span<const Elem>(reinterpret_cast<const Elem*>(info.data), info.elementCount);
    }
};

template <typename ListT, typename ElemT, ElementKind ExactKind,
          bool (*SlowDecode)(Value, ElemT*, size_t, std::vector<ElemT>&, ListT&)>
struct NumericListArgStorage {
    static constexpr size_t kInlineCap = 64;
    Persistent directRef;
    bool isDirect = false;
    bool hasDecoded = false;
    bool useOverflow = false;
    size_t decodedCount = 0;
    ElemT inlineBuf[kInlineCap]{};
    std::vector<ElemT> overflow;

    explicit NumericListArgStorage(Value v) {
        TypedArrayInfo info = typedArrayInfo(v);
        if (info.data && info.elementKind == ExactKind) {
            directRef.set(v);
            isDirect = true;
            return;
        }
        ListT tmp{};
        if (SlowDecode(v, inlineBuf, kInlineCap, overflow, tmp)) {
            hasDecoded = true;
            decodedCount = tmp.count;
            useOverflow = !overflow.empty();
        }
    }

    ListT get() const noexcept {
        if (isDirect) {
            return FastAbiType<ListT>::fromAbi(directRef.get().rawBits());
        }
        if (!hasDecoded) return {};
        return ListT{useOverflow ? overflow.data() : inlineBuf, decodedCount};
    }
};

template <>
struct ArgStorage<Float32List>
    : NumericListArgStorage<Float32List, float, elements::Float32, &decodeFloat32ListSlow> {
    using NumericListArgStorage::NumericListArgStorage;
};

template <>
struct ArgStorage<Float64List>
    : NumericListArgStorage<Float64List, double, elements::Float64, &decodeFloat64ListSlow> {
    using NumericListArgStorage::NumericListArgStorage;
};

template <>
struct ArgStorage<Int32List>
    : NumericListArgStorage<Int32List, int32_t, elements::Int32, &decodeInt32ListSlow> {
    using NumericListArgStorage::NumericListArgStorage;
};

template <>
struct ArgStorage<Uint32List>
    : NumericListArgStorage<Uint32List, uint32_t, elements::Uint32, &decodeUint32ListSlow> {
    using NumericListArgStorage::NumericListArgStorage;
};

template <>
struct ArgStorage<Uint8List>
    : NumericListArgStorage<Uint8List, uint8_t, elements::Uint8, &decodeUint8ListSlow> {
    using NumericListArgStorage::NumericListArgStorage;
};

template <typename ListT, ElementKind ExactKind>
struct MutableTypedListArgStorage {
    Persistent ref;
    bool valid = false;

    explicit MutableTypedListArgStorage(Value v) {
        TypedArrayInfo info = typedArrayInfo(v);
        if (info.data && info.elementKind == ExactKind) {
            ref.set(v);
            valid = true;
        }
    }

    ListT get() const noexcept {
        if (!valid) return {};
        return FastAbiType<ListT>::fromAbi(ref.get().rawBits());
    }
};

template <>
struct ArgStorage<MutableFloat32List> : MutableTypedListArgStorage<MutableFloat32List, elements::Float32> {
    using MutableTypedListArgStorage::MutableTypedListArgStorage;
};

template <>
struct ArgStorage<MutableFloat64List> : MutableTypedListArgStorage<MutableFloat64List, elements::Float64> {
    using MutableTypedListArgStorage::MutableTypedListArgStorage;
};

template <>
struct ArgStorage<MutableInt32List> : MutableTypedListArgStorage<MutableInt32List, elements::Int32> {
    using MutableTypedListArgStorage::MutableTypedListArgStorage;
};

template <>
struct ArgStorage<MutableUint32List> : MutableTypedListArgStorage<MutableUint32List, elements::Uint32> {
    using MutableTypedListArgStorage::MutableTypedListArgStorage;
};

template <>
struct ArgStorage<MutableUint8List> : MutableTypedListArgStorage<MutableUint8List, elements::Uint8> {
    using MutableTypedListArgStorage::MutableTypedListArgStorage;
};

template <>
struct ArgStorage<BufferView> {
    Persistent ref;
    bool valid = false;

    explicit ArgStorage(Value v) {
        if (decodeBufferView(v)) {
            ref.set(v);
            valid = true;
        }
    }

    BufferView get() const noexcept {
        if (!valid) return {};
        return decodeBufferView(ref.get());
    }
};

template <>
struct ArgStorage<MutableBufferView> {
    Persistent ref;
    bool valid = false;

    explicit ArgStorage(Value v) {
        if (decodeMutableBufferView(v)) {
            ref.set(v);
            valid = true;
        }
    }

    MutableBufferView get() const noexcept {
        if (!valid) return {};
        return decodeMutableBufferView(ref.get());
    }
};

template <typename U>
struct ArgStorage<std::optional<U>> {
    std::optional<ArgStorage<U>> inner;

    explicit ArgStorage(Value v) {
        if (!isUndefined(v)) inner.emplace(v);
    }
    std::optional<U> get() {
        if (!inner.has_value()) return std::nullopt;
        return inner->get();
    }
};

// ---- MSVC-safe exception bridge --------------------------------------------
// Never allocate or call throwError/throwOutOfMemory inside a catch block:
// on MSVC, catch blocks execute with thrown-from stack frames still live.
// BrassException does not inherit from std::exception, so JS throws pass through.
template <bool IsNoexcept, typename Fn>
uint64_t invokeGuarded(Fn&& fn) {
    if constexpr (IsNoexcept) {
        return std::forward<Fn>(fn)();
    } else {
        bool oom = false;
        std::string errMsg;
        try {
            return std::forward<Fn>(fn)();
        } catch (const std::bad_alloc&) {
            oom = true;
        } catch (const std::exception& e) {
            const char* w = e.what();
            errMsg = (w && *w) ? w : "a native call failed";
        }
        if (oom) throwOutOfMemory();
        throwError(errMsg);
    }
}

// ---- function / member pointer traits --------------------------------------

template <typename T>
struct MemberFieldTraits;
template <typename C, typename M>
struct MemberFieldTraits<M C::*> {
    using Class = C;
    using Value = M;
};

template <typename T>
struct FnTraits;

template <typename R, typename... Args>
struct FnTraits<R (*)(Args...)> {
    using Return = R;
    using Params = std::tuple<Args...>;
    static constexpr size_t arity = sizeof...(Args);
    static constexpr bool isNoexcept = false;
};
template <typename R, typename... Args>
struct FnTraits<R (*)(Args...) noexcept> : FnTraits<R (*)(Args...)> {
    static constexpr bool isNoexcept = true;
};

template <typename C, typename R, typename... Args>
struct FnTraits<R (C::*)(Args...)> {
    using Class = C;
    using Return = R;
    using Params = std::tuple<Args...>;
    static constexpr size_t arity = sizeof...(Args);
    static constexpr bool isNoexcept = false;
};
template <typename C, typename R, typename... Args>
struct FnTraits<R (C::*)(Args...) const> : FnTraits<R (C::*)(Args...)> {};
template <typename C, typename R, typename... Args>
struct FnTraits<R (C::*)(Args...) noexcept> : FnTraits<R (C::*)(Args...)> {
    static constexpr bool isNoexcept = true;
};
template <typename C, typename R, typename... Args>
struct FnTraits<R (C::*)(Args...) const noexcept> : FnTraits<R (C::*)(Args...)> {
    static constexpr bool isNoexcept = true;
};

template <typename ParamsTuple, size_t I = 0>
consteval uint32_t leadingRequiredCount() {
    if constexpr (I >= std::tuple_size_v<ParamsTuple>) {
        return 0;
    } else if constexpr (kIsOptional<std::tuple_element_t<I, ParamsTuple>>) {
        return 0;
    } else {
        return 1 + leadingRequiredCount<ParamsTuple, I + 1>();
    }
}

template <bool RequireAllArgs, typename ParamsTuple, size_t... Is>
auto decodeArgs(uint32_t argc, const uint64_t* argv, std::index_sequence<Is...>) {
    if constexpr (sizeof...(Is) == 0) {
        (void)argc;
        (void)argv;
        return std::tuple<>{};
    } else {
        auto checkedAt = [argc, argv]<size_t I>() -> Value {
            Value v = I < argc ? Value::fromRawBits(argv[I]) : undefined();
            if constexpr (RequireAllArgs && !kIsOptional<std::tuple_element_t<I, ParamsTuple>>) {
                if (I >= argc || isUndefined(v)) {
                    throwTypeError("Missing required argument " + std::to_string(I + 1));
                }
            }
            return v;
        };
        return std::tuple<ArgStorage<std::tuple_element_t<Is, ParamsTuple>>...>(
            checkedAt.template operator()<Is>()...);
    }
}

template <typename R, typename CallFn>
uint64_t encodeReturn(CallFn&& call) {
    if constexpr (std::is_void_v<R>) {
        std::forward<CallFn>(call)();
        return undefined().rawBits();
    } else {
        return TypeCodec<std::remove_cvref_t<R>>::toJs(std::forward<CallFn>(call)()).rawBits();
    }
}

inline std::span<const Value> argSpan(uint32_t argc, const uint64_t* argv) {
    static_assert(sizeof(Value) == sizeof(uint64_t) && std::is_trivially_copyable_v<Value>);
    return {reinterpret_cast<const Value*>(argv), argc};
}

template <auto FnPtr, bool RequireAllArgs>
uint64_t freeFnThunk(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    using Traits = FnTraits<decltype(FnPtr)>;
    return invokeGuarded<Traits::isNoexcept>([&]() -> uint64_t {
        auto args = decodeArgs<RequireAllArgs, typename Traits::Params>(
            argc, argv, std::make_index_sequence<Traits::arity>{});
        const auto call = [&]() {
            return encodeReturn<typename Traits::Return>([&]() {
                return std::apply(
                    [](auto&... a) { return (*FnPtr)(a.get()...); },
                    args);
            });
        };
        if constexpr (kTakesValue<typename Traits::Params>) return watchBound<FnPtr>(argSpan(argc, argv), call);
        else return call();
    });
}

template <HostClass* P> struct IsNonNullHostClassPtr : std::true_type {};
template <> struct IsNonNullHostClassPtr<nullptr> : std::false_type {};
template <HostClass* P> inline constexpr bool kIsNonNullHostClassPtr = IsNonNullHostClassPtr<P>::value;

template <typename T, HostClass* HcPtr>
T* unwrapSelf(uint64_t thisBits) {
    HostClass& hc = []() -> HostClass& {
        if constexpr (kIsNonNullHostClassPtr<HcPtr>) {
            return *HcPtr;
        } else {
            return ClassTraits<T>::hostClass();
        }
    }();
    void* p = hc.unwrap(Value::fromRawBits(thisBits));
    if (!p) {
        if constexpr (HasClassTraits<T>) {
            throwTypeError(std::string("Illegal invocation on ") + ClassTraits<T>::jsName);
        } else {
            throwTypeError("Illegal invocation");
        }
    }
    return static_cast<T*>(p);
}

template <typename T, HostClass* HcPtr, auto MethodPtr, bool RequireAllArgs>
uint64_t methodThunk(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    using Traits = FnTraits<decltype(MethodPtr)>;
    static_assert(std::is_base_of_v<typename Traits::Class, T>,
                  "Method does not belong to bound class");
    return invokeGuarded<Traits::isNoexcept>([&]() -> uint64_t {
        volatile uint64_t keepThis = thisBits;
        T* self = unwrapSelf<T, HcPtr>(thisBits);
        auto args = decodeArgs<RequireAllArgs, typename Traits::Params>(
            argc, argv, std::make_index_sequence<Traits::arity>{});
        const auto call = [&]() {
            return encodeReturn<typename Traits::Return>([&]() {
                return std::apply(
                    [self](auto&... a) { return (self->*MethodPtr)(a.get()...); },
                    args);
            });
        };
        uint64_t ret;
        if constexpr (kTakesValue<typename Traits::Params>) ret = watchBound<MethodPtr>(argSpan(argc, argv), call);
        else ret = call();
        (void)keepThis;
        return ret;
    });
}

template <typename T, HostClass* HcPtr, auto FieldPtr>
uint64_t fieldGetThunk(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    using FTraits = MemberFieldTraits<decltype(FieldPtr)>;
    static_assert(std::is_base_of_v<typename FTraits::Class, T>,
                  "Field does not belong to bound class");
    return invokeGuarded<false>([&]() -> uint64_t {
        T* self = unwrapSelf<T, HcPtr>(thisBits);
        return TypeCodec<std::remove_cvref_t<typename FTraits::Value>>::toJs(self->*FieldPtr)
            .rawBits();
    });
}

template <typename T, HostClass* HcPtr, auto FieldPtr>
uint64_t fieldSetThunk(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    using FTraits = MemberFieldTraits<decltype(FieldPtr)>;
    static_assert(std::is_base_of_v<typename FTraits::Class, T>,
                  "Field does not belong to bound class");
    return invokeGuarded<false>([&]() -> uint64_t {
        volatile uint64_t keepThis = thisBits;
        T* self = unwrapSelf<T, HcPtr>(thisBits);
        Value v = argc > 0 ? Value::fromRawBits(argv[0]) : undefined();
        ArgStorage<typename FTraits::Value> decoded(v);
        self->*FieldPtr = decoded.get();
        (void)keepThis;
        return undefined().rawBits();
    });
}

template <typename T, typename... Args>
Value constructInstance(HostClass& hc, std::span<const Value> args) {
    return Value::fromRawBits(invokeGuarded<false>([&]() -> uint64_t {
        uint64_t rawArgs[kFastInlineArgs];
        std::vector<Persistent> rootedArgs;
        std::vector<uint64_t> heapArgs;
        const uint64_t* argv = nullptr;
        if (args.size() <= kFastInlineArgs) {
            for (size_t i = 0; i < args.size(); ++i) rawArgs[i] = args[i].rawBits();
            argv = rawArgs;
        } else {
            rootedArgs.reserve(args.size());
            heapArgs.resize(args.size());
            for (size_t i = 0; i < args.size(); ++i) {
                rootedArgs.emplace_back(args[i]);
                heapArgs[i] = args[i].rawBits();
            }
            argv = heapArgs.data();
        }
        auto decoded = decodeArgs<false, std::tuple<Args...>>(
            static_cast<uint32_t>(args.size()), argv, std::index_sequence_for<Args...>{});
        auto inst = std::apply(
            [](auto&... a) { return std::make_unique<T>(a.get()...); },
            decoded);
        return hc.createInstance(std::move(inst)).rawBits();
    }));
}

}  // namespace detail

// ---- NamespaceBinding ------------------------------------------------------

class NamespaceBinding {
public:
    explicit NamespaceBinding(Value target, std::string_view nsName = {})
        : builder_(target), nsName_(nsName) {}

    template <auto GetFn>
    NamespaceBinding& prop(const char* name) {
        using Traits = detail::FnTraits<decltype(GetFn)>;
        static_assert(Traits::arity == 0 && !std::is_void_v<typename Traits::Return>,
                      "Namespace getter must take 0 arguments and return a value");
        detail::tryRegisterFastFree<GetFn, false>(nsName_, name, "get", &detail::freeFnThunk<GetFn, false>);
        builder_.accessorDirect(name, &detail::freeFnThunk<GetFn, false>, nullptr);
        return *this;
    }

    template <auto GetFn, auto SetFn>
    NamespaceBinding& prop(const char* name) {
        using GTraits = detail::FnTraits<decltype(GetFn)>;
        using STraits = detail::FnTraits<decltype(SetFn)>;
        static_assert(GTraits::arity == 0 && !std::is_void_v<typename GTraits::Return>,
                      "Namespace getter must take 0 arguments and return a value");
        static_assert(STraits::arity == 1 && std::is_void_v<typename STraits::Return>,
                      "Namespace setter must take 1 argument and return void");
        detail::tryRegisterFastFree<GetFn, false>(nsName_, name, "get", &detail::freeFnThunk<GetFn, false>);
        detail::tryRegisterFastFree<SetFn, false>(nsName_, name, "set", &detail::freeFnThunk<SetFn, false>);
        builder_.accessorDirect(name, &detail::freeFnThunk<GetFn, false>,
                                &detail::freeFnThunk<SetFn, false>);
        return *this;
    }

    template <auto Fn>
    NamespaceBinding& fn(const char* name, int32_t jsLengthOverride = -1) {
        using Traits = detail::FnTraits<decltype(Fn)>;
        const uint32_t jsLen = jsLengthOverride >= 0
                                   ? static_cast<uint32_t>(jsLengthOverride)
                                   : detail::leadingRequiredCount<typename Traits::Params>();
        detail::tryRegisterFastFree<Fn, false>(nsName_, name, "fn", &detail::freeFnThunk<Fn, false>);
        detail::nameBound<Fn>(name);
        builder_.defDirect(name, jsLen, &detail::freeFnThunk<Fn, false>);
        return *this;
    }

    template <auto Fn>
    NamespaceBinding& requiredFn(const char* name, int32_t jsLengthOverride = -1) {
        using Traits = detail::FnTraits<decltype(Fn)>;
        const uint32_t jsLen = jsLengthOverride >= 0
                                   ? static_cast<uint32_t>(jsLengthOverride)
                                   : detail::leadingRequiredCount<typename Traits::Params>();
        detail::tryRegisterFastFree<Fn, true>(nsName_, name, "fn", &detail::freeFnThunk<Fn, true>);
        detail::nameBound<Fn>(name);
        builder_.defDirect(name, jsLen, &detail::freeFnThunk<Fn, true>);
        return *this;
    }

    NamespaceBinding& rawFn(const char* name, uint32_t arity, NativeFn fn) {
        builder_.def(name, arity, std::move(fn));
        return *this;
    }

    NamespaceBinding& rawProp(const char* name, NativeFn get, NativeFn set = nullptr) {
        if (set) {
            builder_.accessor(name, std::move(get), std::move(set));
        } else {
            builder_.accessor(name, std::move(get));
        }
        return *this;
    }

    Value get() const { return builder_.get(); }
    Value build() const { return builder_.build(); }

private:
    ObjectBuilder builder_;
    std::string nsName_;
};

inline NamespaceBinding bindNamespace(Value targetObj, std::string_view nsName = {}) {
    return NamespaceBinding(targetObj, nsName);
}

// ---- ClassBinding<T> -------------------------------------------------------

template <typename T, HostClass* HcPtr = nullptr>
class ClassBinding {
public:
    static constexpr bool kHasStaticHostClass =
        detail::kIsNonNullHostClassPtr<HcPtr> || HasClassTraits<T>;

    ClassBinding(HostClass& hc, const char* name, bool global = true)
        : hc_(hc), name_(name), global_(global) {}

    template <typename... Args>
    ClassBinding& ctor() {
        ctorArity_ = detail::leadingRequiredCount<std::tuple<Args...>>();
        HostClass* hcPtr = &hc_;
        ctorFn_ = [hcPtr](Value, std::span<const Value> args) -> Value {
            return detail::constructInstance<T, Args...>(*hcPtr, args);
        };
        return *this;
    }

    ClassBinding& nonConstructible() {
        ctorArity_ = 0;
        ctorFn_ = nullptr;
        return *this;
    }

    ClassBinding& rawCtor(uint32_t arity, NativeFn fn) {
        ctorArity_ = arity;
        ctorFn_ = std::move(fn);
        return *this;
    }

    template <auto FieldPtr>
    ClassBinding& field(const char* name) {
        if constexpr (kHasStaticHostClass) {
            detail::tryRegisterFastField<T, FieldPtr>(hc_, name_, name, &detail::fieldGetThunk<T, HcPtr, FieldPtr>,
                                                      &detail::fieldSetThunk<T, HcPtr, FieldPtr>);
            steps_.push_back([name](ObjectBuilder& proto) {
                proto.accessorDirect(name, &detail::fieldGetThunk<T, HcPtr, FieldPtr>,
                                     &detail::fieldSetThunk<T, HcPtr, FieldPtr>);
            });
        } else {
            HostClass* hcPtr = &hc_;
            steps_.push_back([name, hcPtr](ObjectBuilder& proto) {
                proto.accessor(
                    name,
                    [hcPtr](Value self, std::span<const Value>) -> Value {
                        void* p = hcPtr->unwrap(self);
                        if (!p) throwTypeError("Illegal invocation");
                        return detail::TypeCodec<std::remove_cvref_t<
                            typename detail::MemberFieldTraits<decltype(FieldPtr)>::Value>>::
                            toJs(static_cast<T*>(p)->*FieldPtr);
                    },
                    [hcPtr](Value self, std::span<const Value> args) -> Value {
                        void* p = hcPtr->unwrap(self);
                        if (!p) throwTypeError("Illegal invocation");
                        Value v = args.empty() ? undefined() : args[0];
                        detail::ArgStorage<
                            typename detail::MemberFieldTraits<decltype(FieldPtr)>::Value>
                            decoded(v);
                        static_cast<T*>(p)->*FieldPtr = decoded.get();
                        return undefined();
                    });
            });
        }
        return *this;
    }

    template <auto FieldPtr>
    ClassBinding& readonlyField(const char* name) {
        if constexpr (kHasStaticHostClass) {
            detail::tryRegisterFastField<T, FieldPtr>(hc_, name_, name, &detail::fieldGetThunk<T, HcPtr, FieldPtr>,
                                                      nullptr);
            steps_.push_back([name](ObjectBuilder& proto) {
                proto.accessorDirect(name, &detail::fieldGetThunk<T, HcPtr, FieldPtr>, nullptr);
            });
        } else {
            HostClass* hcPtr = &hc_;
            steps_.push_back([name, hcPtr](ObjectBuilder& proto) {
                proto.accessor(name, [hcPtr](Value self, std::span<const Value>) -> Value {
                    void* p = hcPtr->unwrap(self);
                    if (!p) throwTypeError("Illegal invocation");
                    return detail::TypeCodec<std::remove_cvref_t<
                        typename detail::MemberFieldTraits<decltype(FieldPtr)>::Value>>::
                        toJs(static_cast<T*>(p)->*FieldPtr);
                });
            });
        }
        return *this;
    }

    template <auto GetPtr>
    ClassBinding& prop(const char* name) {
        using Traits = detail::FnTraits<decltype(GetPtr)>;
        static_assert(Traits::arity == 0 && !std::is_void_v<typename Traits::Return>,
                      "Class getter must take 0 arguments and return a value");
        static_assert(kHasStaticHostClass, "prop<> requires ClassTraits<T> or HostClass* NTTP");
        detail::tryRegisterFastMethod<T, GetPtr, false>(hc_, name_, name, "get",
                                                        &detail::methodThunk<T, HcPtr, GetPtr, false>);
        steps_.push_back([name](ObjectBuilder& proto) {
            proto.accessorDirect(name, &detail::methodThunk<T, HcPtr, GetPtr, false>, nullptr);
        });
        return *this;
    }

    template <auto GetPtr, auto SetPtr>
    ClassBinding& prop(const char* name) {
        using GTraits = detail::FnTraits<decltype(GetPtr)>;
        using STraits = detail::FnTraits<decltype(SetPtr)>;
        static_assert(GTraits::arity == 0 && !std::is_void_v<typename GTraits::Return>,
                      "Class getter must take 0 arguments and return a value");
        static_assert(STraits::arity == 1 && std::is_void_v<typename STraits::Return>,
                      "Class setter must take 1 argument and return void");
        static_assert(kHasStaticHostClass, "prop<> requires ClassTraits<T> or HostClass* NTTP");
        detail::tryRegisterFastMethod<T, GetPtr, false>(hc_, name_, name, "get",
                                                        &detail::methodThunk<T, HcPtr, GetPtr, false>);
        detail::tryRegisterFastMethod<T, SetPtr, false>(hc_, name_, name, "set",
                                                        &detail::methodThunk<T, HcPtr, SetPtr, false>);
        steps_.push_back([name](ObjectBuilder& proto) {
            proto.accessorDirect(name, &detail::methodThunk<T, HcPtr, GetPtr, false>,
                                 &detail::methodThunk<T, HcPtr, SetPtr, false>);
        });
        return *this;
    }

    template <auto MethodPtr>
    ClassBinding& method(const char* name, int32_t jsLengthOverride = -1) {
        using Traits = detail::FnTraits<decltype(MethodPtr)>;
        static_assert(kHasStaticHostClass, "method<> requires ClassTraits<T> or HostClass* NTTP");
        const uint32_t jsLen = jsLengthOverride >= 0
                                   ? static_cast<uint32_t>(jsLengthOverride)
                                   : detail::leadingRequiredCount<typename Traits::Params>();
        detail::tryRegisterFastMethod<T, MethodPtr, false>(hc_, name_, name, "method",
                                                           &detail::methodThunk<T, HcPtr, MethodPtr, false>);
        detail::nameBound<MethodPtr>(name);
        steps_.push_back([name, jsLen](ObjectBuilder& proto) {
            proto.defDirect(name, jsLen, &detail::methodThunk<T, HcPtr, MethodPtr, false>);
        });
        return *this;
    }

    template <auto MethodPtr>
    ClassBinding& requiredMethod(const char* name, int32_t jsLengthOverride = -1) {
        using Traits = detail::FnTraits<decltype(MethodPtr)>;
        static_assert(kHasStaticHostClass,
                      "requiredMethod<> requires ClassTraits<T> or HostClass* NTTP");
        const uint32_t jsLen = jsLengthOverride >= 0
                                   ? static_cast<uint32_t>(jsLengthOverride)
                                   : detail::leadingRequiredCount<typename Traits::Params>();
        detail::tryRegisterFastMethod<T, MethodPtr, true>(hc_, name_, name, "method",
                                                          &detail::methodThunk<T, HcPtr, MethodPtr, true>);
        detail::nameBound<MethodPtr>(name);
        steps_.push_back([name, jsLen](ObjectBuilder& proto) {
            proto.defDirect(name, jsLen, &detail::methodThunk<T, HcPtr, MethodPtr, true>);
        });
        return *this;
    }

    ClassBinding& rawMethod(const char* name, uint32_t arity, NativeFn fn) {
        steps_.push_back([name, arity, fn = std::move(fn)](ObjectBuilder& proto) {
            proto.def(name, arity, fn);
        });
        return *this;
    }

    ClassBinding& rawProp(const char* name, NativeFn get, NativeFn set = nullptr) {
        steps_.push_back([name, get = std::move(get), set = std::move(set)](ObjectBuilder& proto) {
            if (set) {
                proto.accessor(name, get, set);
            } else {
                proto.accessor(name, get);
            }
        });
        return *this;
    }

    ClassBinding& decorate(std::function<void(ObjectBuilder&)> fn) {
        steps_.push_back(std::move(fn));
        return *this;
    }

    ClassBinding& inherit(const HostClass& base) {
        base_ = &base;
        return *this;
    }

    HostClass& install() {
        hc_.install(
            name_, ctorArity_, std::move(ctorFn_),
            [this](ObjectBuilder& proto) {
                for (auto& step : steps_) step(proto);
            },
            global_);
        if (base_) hc_.inherit(*base_);
        return hc_;
    }

private:
    HostClass& hc_;
    const char* name_;
    bool global_;
    uint32_t ctorArity_ = 0;
    NativeFn ctorFn_;
    const HostClass* base_ = nullptr;
    std::vector<std::function<void(ObjectBuilder&)>> steps_;
};

template <typename T>
    requires HasClassTraits<T>
ClassBinding<T> bindClass(bool global = true) {
    return ClassBinding<T>(ClassTraits<T>::hostClass(), ClassTraits<T>::jsName, global);
}

template <typename T, HostClass* HcPtr = nullptr>
ClassBinding<T, HcPtr> bindClass(HostClass& hc, const char* name, bool global = true) {
    return ClassBinding<T, HcPtr>(hc, name, global);
}

}  // namespace bronze::embed
