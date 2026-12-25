#pragma once

// Value construction, predicates, coercions, and host->JS call entry points
// extracted from embed/embed.h so every header stays compact and hot scalar
// conversions (`fromDouble`, `toDouble`, `isNumber`, `fromBool`, `toBool`,
// tag predicates) inline directly at C++ binding call sites with zero DLL/TU
// trampoline overhead.

#include <cmath>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

#include "runtime/value.h"

namespace bronze::embed {

using Value = bronze::Value;

// ---- calling into compiled code (embed.cpp) --------------------------------

// One call's outcome: the returned value, or the thrown one. `thrown` false
// with `value` set is the only success shape — there is no third state.
struct CallResult {
    Value value;
    bool thrown{false};
};

// Call a JS function value with `thisValue` and `args`, through the same
// dynamic-call machinery compiled call sites use (bronze_dynamic_call).
BRONZE_EMBED_API CallResult call(Value fn, Value thisValue, std::span<const Value> args);

// `new fn(...args)` through the same machinery a compiled `new` uses.
BRONZE_EMBED_API CallResult construct(Value fn, std::span<const Value> args);

// `obj.key = v` as a program's strict code spells it: a setter on the object or
// its prototypes runs, and what is read-only refuses. Not setProperty, which
// DEFINES an own property and so hides a class's accessor behind a dead value.
// What the assignment throws is the result's, as call()'s is. ALLOCATES.
BRONZE_EMBED_API CallResult assignProperty(Value obj, std::string_view key, Value v);

// Parse a UTF-8 JSON string into bronze heap values (objects, arrays, primitives).
BRONZE_EMBED_API CallResult parseJson(std::string_view jsonUtf8);

// Runs `body` and reports a JS throw out of it as a thrown result.
BRONZE_EMBED_API CallResult catchThrow(const std::function<Value()>& body);

// ---- value conversions (inline hot paths + embed.cpp slow paths) -----------

inline Value undefined() noexcept { return Value::fromUndefined(); }
inline Value null() noexcept { return Value::fromNull(); }
inline Value fromDouble(double d) noexcept { return Value::fromDouble(d); }
inline Value fromBool(bool b) noexcept { return Value::fromBool(b); }

// UTF-8 in, heap string out, decoded as the WHATWG decoder does. ALLOCATES.
BRONZE_EMBED_API Value fromUtf8(std::string_view utf8);

// Slow paths for non-primitive coercions (BigInt / String / Object ToPrimitive).
BRONZE_EMBED_API double toDoubleSlow(Value v);
BRONZE_EMBED_API bool toBoolSlow(Value v);

// ToNumber over primitives (inlines the 1-instruction numeric fast path).
inline double toDouble(Value v) {
    return v.isNumber() ? v.asNumber() : toDoubleSlow(v);
}

BRONZE_EMBED_API uint64_t toUint64(Value v);
BRONZE_EMBED_API int64_t toInt64(Value v);

// JS truthiness — the `if (v)` answer, never a strict-bool unbox.
inline bool toBool(Value v) {
    if (v.isBool()) return v.asBool();
    if (v.isUndefined() || v.isNull()) return false;
    if (v.isNumber()) {
        double d = v.asNumber();
        return d != 0.0 && !std::isnan(d);
    }
    return toBoolSlow(v);
}

// The string's bytes as UTF-8 for a string value; ToString for other primitives.
BRONZE_EMBED_API std::string toUtf8(Value v);

// The report a program's main makes of an uncaught throw (Error + stack).
BRONZE_EMBED_API std::string uncaughtReport(Value thrown);

inline bool isUndefined(Value v) noexcept { return v.isUndefined(); }
inline bool isNull(Value v) noexcept { return v.isNull(); }
BRONZE_EMBED_API bool isFunction(Value v);
inline bool isObject(Value v) noexcept { return v.isObject(); }
inline bool isSymbol(Value v) noexcept { return v.isSymbol(); }
inline bool isNumber(Value v) noexcept { return v.isNumber(); }
inline bool isBigInt(Value v) noexcept { return v.isBigInt(); }
inline bool isString(Value v) noexcept { return v.isString(); }
inline bool isBool(Value v) noexcept { return v.isBool(); }
BRONZE_EMBED_API bool isPromise(Value v);
BRONZE_EMBED_API bool isArrayBuffer(Value v);
BRONZE_EMBED_API bool isTypedArray(Value v);

}  // namespace bronze::embed
