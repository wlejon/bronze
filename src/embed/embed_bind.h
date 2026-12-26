#pragma once

// Zero-glue C++20 bindings over bronze::embed.
//
// Binds C++ classes, struct fields, methods, getters/setters, and namespace
// functions directly to bronze's env-free DirectNativeFn calling convention,
// deducing parameter/return codecs and signatures from C++ member and function
// pointers at compile time with zero codegen and zero JS wrapper boilerplate.

#include <bit>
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

}  // namespace detail
}  // namespace bronze::embed

#include "embed/embed_bind_codec.h"

namespace bronze::embed {
namespace detail {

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

// Strictly left-to-right argument storage: bases are initialized in the order
// they are named, where std::tuple on libstdc++ constructs in reverse. One flat
// layer, since a recursion here nests a lambda type for each argument in the
// name of the one before, and MSVC runs out of heap at a dozen. Incoming JS
// arguments come from RootedArgs so earlier argument
// coercions never leave later arguments stale.
template <size_t I, typename Param>
struct OrderedArg {
    ArgStorage<std::remove_cvref_t<Param>> stored;

    explicit OrderedArg(Value v) : stored(v) {}
};

template <typename Indices, typename... Args>
struct OrderedArgs;

template <size_t... Is, typename... Args>
struct OrderedArgs<std::index_sequence<Is...>, Args...> : OrderedArg<Is, Args>... {
    template <typename Getter>
    explicit OrderedArgs([[maybe_unused]] const Getter& get)
        : OrderedArg<Is, Args>(get.template operator()<Is>())... {}

    template <typename Fn>
    decltype(auto) apply(Fn&& fn) {
        return std::forward<Fn>(fn)(static_cast<OrderedArg<Is, Args>&>(*this).stored.get()...);
    }
};

template <typename ParamsTuple>
struct OrderedArgsFor;
template <typename... Args>
struct OrderedArgsFor<std::tuple<Args...>> {
    using Type = OrderedArgs<std::index_sequence_for<Args...>, Args...>;
};

// Whether reading `v` as a Param can neither allocate nor run JS, so that no
// collection moves the arguments after it. A pointer to a bound class is only
// unwrapped, and a number is a number already; a string may be flattened and an
// object's valueOf called.
template <typename Param>
struct DecodesInPlace {
    static bool test(Value v) {
        if constexpr (std::is_same_v<Param, bool> || std::is_same_v<Param, Value>) return true;
        else if constexpr (std::is_arithmetic_v<Param>) return !v.isPointer();
        else return false;
    }
};
template <typename C>
    requires HasClassTraits<C>
struct DecodesInPlace<C*> {
    static bool test(Value) { return true; }
};
template <typename C>
    requires HasClassTraits<C>
struct DecodesInPlace<Nullable<C>> {
    static bool test(Value) { return true; }
};
template <typename U>
struct DecodesInPlace<std::optional<U>> {
    static bool test(Value v) { return v.isUndefined() || DecodesInPlace<std::remove_cvref_t<U>>::test(v); }
};

// The arguments a call came with, each at its current address until the call
// returns. A root costs more than most calls do, so one is taken only for a
// heap value that something may move: one decoded after an argument whose own
// decoding may collect, or, where the values are looked at again after all are
// decoded (callWatchedRooted), any of them.
template <typename ParamsTuple>
class RootedArgs {
    static constexpr size_t N = std::tuple_size_v<ParamsTuple>;
    static_assert(N <= 64, "one bit for each argument");

public:
    // `argv` outlives this: it is the caller's, and stays for the call.
    RootedArgs(size_t argc, const uint64_t* argv) : argv_(argv), count_(argc < N ? argc : N) {
        if constexpr (N > 0) {
            const size_t mover = firstMover(std::make_index_sequence<N>{});
            if (mover >= count_) return;
            for (size_t i = kTakesValue<ParamsTuple> ? 0 : mover + 1; i < count_; ++i) {
                const Value v = Value::fromRawBits(argv[i]);
                if (!v.isPointer()) continue;
                ::new (static_cast<void*>(slot(i))) Persistent(v);
                rooted_ |= uint64_t{1} << i;
            }
        }
    }
    ~RootedArgs() {
        for (uint64_t left = rooted_; left; left &= left - 1) slot(std::countr_zero(left))->~Persistent();
    }
    RootedArgs(const RootedArgs&) = delete;
    RootedArgs& operator=(const RootedArgs&) = delete;

    size_t count() const { return count_; }
    Value operator[](size_t i) const {
        return rooted_ >> i & 1 ? slot(i)->get() : Value::fromRawBits(argv_[i]);
    }

private:
    Persistent* slot(size_t i) const {
        return std::launder(reinterpret_cast<Persistent*>(roots_ + i * sizeof(Persistent)));
    }
    template <size_t... Is>
    size_t firstMover(std::index_sequence<Is...>) const {
        size_t at = count_;
        (void)((Is < count_ &&
                !DecodesInPlace<std::remove_cvref_t<std::tuple_element_t<Is, ParamsTuple>>>::test(
                    Value::fromRawBits(argv_[Is])) &&
                (at = Is, true)) ||
               ...);
        return at;
    }

    const uint64_t* argv_;
    size_t count_;
    uint64_t rooted_ = 0;
    alignas(Persistent) mutable unsigned char roots_[(N ? N : 1) * sizeof(Persistent)];
};

template <bool RequireAllArgs, typename ParamsTuple>
auto decodeRootedArgs(const RootedArgs<ParamsTuple>& rooted) {
    return typename OrderedArgsFor<ParamsTuple>::Type([&]<size_t I>() -> Value {
        Value v = I < rooted.count() ? rooted[I] : Value::fromUndefined();
        if constexpr (RequireAllArgs && !kIsOptional<std::tuple_element_t<I, ParamsTuple>>) {
            if (isUndefined(v)) throwTypeError("Missing required argument " + std::to_string(I + 1));
        }
        return v;
    });
}

template <typename R, typename CallFn>
Value encodeReturn(CallFn&& call) {
    if constexpr (std::is_void_v<R>) {
        std::forward<CallFn>(call)();
        return undefined();
    } else {
        return TypeCodec<std::remove_cvref_t<R>>::toJs(std::forward<CallFn>(call)());
    }
}

template <auto FnPtr, typename ParamsTuple, typename CallFn>
uint64_t callWatchedRooted(const RootedArgs<ParamsTuple>& rooted, CallFn&& call) {
    if constexpr (kTakesValue<ParamsTuple>) {
        Value watched[std::tuple_size_v<ParamsTuple>];
        const size_t n = rooted.count();
        for (size_t i = 0; i < n; ++i) watched[i] = rooted[i];
        return watchBound<FnPtr>(std::span<const Value>(watched, n), std::forward<CallFn>(call)).rawBits();
    } else {
        (void)rooted;
        return std::forward<CallFn>(call)().rawBits();
    }
}

template <auto FnPtr, bool RequireAllArgs>
uint64_t freeFnThunk(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    using Traits = FnTraits<decltype(FnPtr)>;
    return invokeGuarded<Traits::isNoexcept>([&]() -> uint64_t {
        const RootedArgs<typename Traits::Params> rooted(argc, argv);
        auto args = decodeRootedArgs<RequireAllArgs>(rooted);
        return callWatchedRooted<FnPtr>(rooted, [&]() -> Value {
            return encodeReturn<typename Traits::Return>([&]() {
                return args.apply([](auto&&... a) { return (*FnPtr)(std::forward<decltype(a)>(a)...); });
            });
        });
    });
}

template <HostClass* P> struct IsNonNullHostClassPtr : std::true_type {};
template <> struct IsNonNullHostClassPtr<nullptr> : std::false_type {};
template <HostClass* P> inline constexpr bool kIsNonNullHostClassPtr = IsNonNullHostClassPtr<P>::value;

template <typename T, HostClass* HcPtr>
T* unwrapSelf(uint64_t thisBits) {
    HostClass& hc = []() -> HostClass& {
        if constexpr (kIsNonNullHostClassPtr<HcPtr>) return *HcPtr;
        else return ClassTraits<T>::hostClass();
    }();
    void* p = hc.unwrap(Value::fromRawBits(thisBits));
    if (!p) {
        if constexpr (HasClassTraits<T>) throwTypeError(std::string("Illegal invocation on ") + ClassTraits<T>::jsName);
        else throwTypeError("Illegal invocation");
    }
    return static_cast<T*>(p);
}

template <typename T, HostClass* HcPtr, auto MethodPtr, bool RequireAllArgs>
uint64_t methodThunk(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    using Traits = FnTraits<decltype(MethodPtr)>;
    static_assert(std::is_base_of_v<typename Traits::Class, T>, "Method does not belong to bound class");
    return invokeGuarded<Traits::isNoexcept>([&]() -> uint64_t {
        Persistent keepThis(Value::fromRawBits(thisBits));
        T* self = unwrapSelf<T, HcPtr>(thisBits);
        const RootedArgs<typename Traits::Params> rooted(argc, argv);
        auto args = decodeRootedArgs<RequireAllArgs>(rooted);
        return callWatchedRooted<MethodPtr>(rooted, [&]() -> Value {
            return encodeReturn<typename Traits::Return>([&]() {
                return args.apply(
                    [self](auto&&... a) { return (self->*MethodPtr)(std::forward<decltype(a)>(a)...); });
            });
        });
    });
}

template <typename T, HostClass* HcPtr, auto FieldPtr>
uint64_t fieldGetThunk(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    using FTraits = MemberFieldTraits<decltype(FieldPtr)>;
    using Decayed = std::remove_cvref_t<typename FTraits::Value>;
    static_assert(std::is_base_of_v<typename FTraits::Class, T>, "Field does not belong to bound class");
    return invokeGuarded<false>([&]() -> uint64_t {
        if constexpr (!std::is_arithmetic_v<Decayed>) {
            Persistent keepThis(Value::fromRawBits(thisBits));
            return TypeCodec<Decayed>::toJs(unwrapSelf<T, HcPtr>(thisBits)->*FieldPtr).rawBits();
        } else {
            return TypeCodec<Decayed>::toJs(unwrapSelf<T, HcPtr>(thisBits)->*FieldPtr).rawBits();
        }
    });
}

template <typename T, HostClass* HcPtr, auto FieldPtr>
uint64_t fieldSetThunk(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    using FTraits = MemberFieldTraits<decltype(FieldPtr)>;
    static_assert(std::is_base_of_v<typename FTraits::Class, T>, "Field does not belong to bound class");
    return invokeGuarded<false>([&]() -> uint64_t {
        Persistent keepThis(Value::fromRawBits(thisBits));
        T* self = unwrapSelf<T, HcPtr>(thisBits);
        ArgStorage<std::remove_cvref_t<typename FTraits::Value>> decoded(
            argc > 0 ? Value::fromRawBits(argv[0]) : undefined());
        self->*FieldPtr = decoded.get();
        return undefined().rawBits();
    });
}

template <typename T, typename... Args>
Value constructInstance(HostClass& hc, std::span<const Value> args) {
    return Value::fromRawBits(invokeGuarded<false>([&]() -> uint64_t {
        const RootedArgs<std::tuple<Args...>> rooted(args.size(), reinterpret_cast<const uint64_t*>(args.data()));
        auto decoded = decodeRootedArgs<false>(rooted);
        auto inst = decoded.apply([](auto&&... a) { return std::make_unique<T>(std::forward<decltype(a)>(a)...); });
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
