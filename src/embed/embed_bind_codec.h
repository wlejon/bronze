#pragma once

// TypeCodec<T> and ArgStorage<T> specializations for bronze::embed::embed_bind.h.
// Included by embed_bind.h after ClassTraits/HasClassTraits/Nullable/Borrowed
// and TypedArrayElementKind are declared.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "embed/embed.h"
#include "embed/embed_fast_call.h"
#include "embed/embed_typed_array.h"

namespace bronze::embed::detail {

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
// (such as toUtf8) during OrderedArgs construction while rooting Value and
// TypedArray handles in Persistent until get() ensures no moving GC can
// invalidate handles or span data pointers.
template <typename Param>
struct ArgStorage {
    using Decayed = std::remove_cvref_t<Param>;
    Decayed val;

    explicit ArgStorage(Value v) : val(TypeCodec<Decayed>::fromJs(v)) {}
    Decayed& get() noexcept { return val; }
};

template <>
struct ArgStorage<Value> {
    // A number or a boolean never moves, and a root for one costs more than the call.
    Value plain;
    std::optional<Persistent> root;

    explicit ArgStorage(Value v) : plain(v) {
        if (v.isPointer()) root.emplace(v);
    }
    Value get() const noexcept { return root ? root->get() : plain; }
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
    Persistent arrRef;

    explicit ArgStorage(Value v) : arrRef(v) {
        TypedArrayInfo info = typedArrayInfo(v);
        if (!info.data || info.elementKind != TypedArrayElementKind<std::remove_const_t<Elem>>::value) {
            throwTypeError("Invalid TypedArray argument");
        }
    }
    std::span<const Elem> get() const {
        TypedArrayInfo info = typedArrayInfo(arrRef.get());
        if (!info.data) {
            throwTypeError("TypedArray buffer was detached");
        }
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
    std::optional<ArgStorage<std::remove_cvref_t<U>>> inner;

    explicit ArgStorage(Value v) {
        if (!isUndefined(v)) inner.emplace(v);
    }
    std::optional<std::remove_cvref_t<U>> get() {
        if (!inner.has_value()) return std::nullopt;
        return inner->get();
    }
};

}  // namespace bronze::embed::detail
