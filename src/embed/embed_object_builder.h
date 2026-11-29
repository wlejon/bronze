#pragma once

// GC-safe object and array builders on the embed surface. Both root their
// receiver in a Persistent and re-store the post-allocation address on every
// mutating call, so callers can populate properties and elements in a fixed
// deterministic order without hand-managing roots across moving collections.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "embed/embed.h"

namespace bronze::embed {

using HostMethodWrapper = NativeFn (*)(std::string_view name, NativeFn fn);
BRONZE_EMBED_API void setHostMethodWrapper(HostMethodWrapper wrapper);
BRONZE_EMBED_API HostMethodWrapper hostMethodWrapper();

struct ObjectBuilder {
    Persistent obj;

    ObjectBuilder() : obj(createObject()) {}
    explicit ObjectBuilder(Value existing) : obj(existing) {}

    void set(std::string_view name, Value v) {
        Persistent valP(v);
        obj.set(setProperty(obj.get(), name, valP.get()));
    }

    void set(std::string_view name, double d) {
        set(name, fromDouble(d));
    }

    void set(std::string_view name, int32_t i) {
        set(name, fromDouble(static_cast<double>(i)));
    }

    void set(std::string_view name, uint32_t u) {
        set(name, fromDouble(static_cast<double>(u)));
    }

    void set(std::string_view name, uint16_t u) {
        set(name, fromDouble(static_cast<double>(u)));
    }

    void set(std::string_view name, int64_t i) {
        set(name, fromDouble(static_cast<double>(i)));
    }

    void set(std::string_view name, uint64_t u) {
        set(name, fromDouble(static_cast<double>(u)));
    }

    void set(std::string_view name, bool b) {
        set(name, fromBool(b));
    }

    void set(std::string_view name, const std::string& s) {
        set(name, fromUtf8(s));
    }

    void set(std::string_view name, const char* s) {
        set(name, fromUtf8(s ? s : ""));
    }

    void set(std::string_view name, std::string_view s) {
        set(name, fromUtf8(s));
    }

    // A data property with the attributes spelled (embed.h defineProperty).
    void define(std::string_view name, Value v, PropertyAttributes attrs) {
        Persistent valP(v);
        obj.set(defineProperty(obj.get(), name, valP.get(), attrs));
    }

    // A WebIDL constant: read-only, enumerable, permanent.
    void defineConstant(std::string_view name, Value v) {
        define(name, v, kConstantAttributes);
    }

    void defineConstant(std::string_view name, double d) {
        defineConstant(name, fromDouble(d));
    }

    void setNull(std::string_view name) {
        set(name, null());
    }

    void setUndefined(std::string_view name) {
        set(name, undefined());
    }

    template <typename F>
        requires std::is_invocable_r_v<Value, std::decay_t<F>&, Value, std::span<const Value>>
    void def(std::string_view name, uint32_t arity, F&& fn) {
        NativeFn wrapped(std::forward<F>(fn));
        if (auto wrap = hostMethodWrapper()) wrapped = wrap(name, std::move(wrapped));
        Persistent f(makeFunction(std::move(wrapped), arity, name));
        obj.set(setProperty(obj.get(), name, f.get()));
    }

    void def(std::string_view name, uint32_t arity, FastNativeFn fn, void* data,
             HandleDestructor dataDtor) {
        Persistent f(makeFunction(fn, data, dataDtor, arity, name));
        obj.set(setProperty(obj.get(), name, f.get()));
    }

    static NativeFn wrapDirectAsNative(DirectNativeFn code) {
        return [code](Value self, std::span<const Value> args) -> Value {
            uint64_t stack[kFastInlineArgs];
            std::vector<uint64_t> heap;
            const uint64_t* argv = nullptr;
            if (args.size() <= kFastInlineArgs) {
                for (size_t i = 0; i < args.size(); ++i) stack[i] = args[i].rawBits();
                argv = stack;
            } else {
                heap.resize(args.size());
                for (size_t i = 0; i < args.size(); ++i) heap[i] = args[i].rawBits();
                argv = heap.data();
            }
            return Value::fromRawBits(
                code(0, self.rawBits(), static_cast<uint32_t>(args.size()), argv));
        };
    }

    void defDirect(std::string_view name, uint32_t jsLength, DirectNativeFn code) {
        if (auto wrap = hostMethodWrapper()) {
            Persistent f(makeFunction(wrap(name, wrapDirectAsNative(code)), jsLength, name));
            obj.set(setProperty(obj.get(), name, f.get()));
            return;
        }
        Persistent f(makeDirectFunction(code, jsLength, name));
        obj.set(setProperty(obj.get(), name, f.get()));
    }

    void accessorDirect(std::string_view name, DirectNativeFn getter, DirectNativeFn setter = nullptr) {
        const std::string getName = "get " + std::string(name);
        auto wrap = hostMethodWrapper();
        Persistent g(wrap ? makeFunction(wrap(name, wrapDirectAsNative(getter)), 0, getName)
                          : makeDirectFunction(getter, 0, getName));
        Value sVal = undefined();
        if (setter) {
            const std::string setName = "set " + std::string(name);
            sVal = wrap ? makeFunction(wrap(name, wrapDirectAsNative(setter)), 1, setName)
                        : makeDirectFunction(setter, 1, setName);
        }
        Persistent s(sVal);
        obj.set(defineAccessor(obj.get(), name, g.get(), s.get(), /*enumerable=*/true));
    }

    template <typename G>
    void accessor(std::string_view name, G&& getter) {
        const std::string getName = "get " + std::string(name);
        NativeFn gFn(std::forward<G>(getter));
        if (auto wrap = hostMethodWrapper()) gFn = wrap(name, std::move(gFn));
        Persistent g(makeFunction(std::move(gFn), 0, getName));
        obj.set(defineAccessor(obj.get(), name, g.get(), undefined(), /*enumerable=*/true));
    }

    template <typename G, typename S>
    void accessor(std::string_view name, G&& getter, S&& setter) {
        const std::string getName = "get " + std::string(name);
        auto wrap = hostMethodWrapper();
        NativeFn gFn(std::forward<G>(getter));
        if (wrap) gFn = wrap(name, std::move(gFn));
        Persistent g(makeFunction(std::move(gFn), 0, getName));
        Value sVal = undefined();
        if constexpr (std::is_same_v<std::decay_t<S>, std::nullptr_t>) {
            (void)setter;
        } else if constexpr (std::is_same_v<std::decay_t<S>, NativeFn> ||
                             std::is_pointer_v<std::decay_t<S>>) {
            if (setter) {
                const std::string setName = "set " + std::string(name);
                NativeFn sFn(std::forward<S>(setter));
                if (wrap) sFn = wrap(name, std::move(sFn));
                sVal = makeFunction(std::move(sFn), 1, setName);
            }
        } else {
            const std::string setName = "set " + std::string(name);
            NativeFn sFn(std::forward<S>(setter));
            if (wrap) sFn = wrap(name, std::move(sFn));
            sVal = makeFunction(std::move(sFn), 1, setName);
        }
        Persistent s(sVal);
        obj.set(defineAccessor(obj.get(), name, g.get(), s.get(), /*enumerable=*/true));
    }

    Value get() const { return obj.get(); }
    Value build() const { return obj.get(); }
};

struct ArrayBuilder {
    Persistent arr;
    uint32_t length = 0;

    ArrayBuilder() : arr(makeArray(0)), length(0) {}
    explicit ArrayBuilder(size_t count)
        : arr(makeArray(static_cast<uint32_t>(count))),
          length(static_cast<uint32_t>(count)) {}

    void set(uint32_t index, Value v) {
        Persistent valP(v);
        arr.set(setElement(arr.get(), index, valP.get()));
        if (index >= length) length = index + 1;
    }

    void set(uint32_t index, double d) {
        set(index, fromDouble(d));
    }

    void set(uint32_t index, int32_t i) {
        set(index, fromDouble(static_cast<double>(i)));
    }

    void set(uint32_t index, uint32_t u) {
        set(index, fromDouble(static_cast<double>(u)));
    }

    void set(uint32_t index, int64_t i) {
        set(index, fromDouble(static_cast<double>(i)));
    }

    void set(uint32_t index, uint64_t u) {
        set(index, fromDouble(static_cast<double>(u)));
    }

    void set(uint32_t index, bool b) {
        set(index, fromBool(b));
    }

    void set(uint32_t index, const std::string& s) {
        set(index, fromUtf8(s));
    }

    void set(uint32_t index, const char* s) {
        set(index, fromUtf8(s ? s : ""));
    }

    void set(uint32_t index, std::string_view s) {
        set(index, fromUtf8(s));
    }

    void push(Value v) {
        set(length, v);
    }

    void push(double d) {
        push(fromDouble(d));
    }

    void push(int32_t i) {
        push(fromDouble(static_cast<double>(i)));
    }

    void push(uint32_t u) {
        push(fromDouble(static_cast<double>(u)));
    }

    void push(int64_t i) {
        push(fromDouble(static_cast<double>(i)));
    }

    void push(uint64_t u) {
        push(fromDouble(static_cast<double>(u)));
    }

    void push(bool b) {
        push(fromBool(b));
    }

    void push(const std::string& s) {
        push(fromUtf8(s));
    }

    void push(const char* s) {
        push(fromUtf8(s ? s : ""));
    }

    void push(std::string_view s) {
        push(fromUtf8(s));
    }

    Value get() const { return arr.get(); }
    Value build() const { return arr.get(); }
};

}  // namespace bronze::embed
