// Type conversion: the boxing and unboxing entry points of the ABI, JS
// ToString / ToNumber / ToPropertyKey, truthiness, strict equality, and the two
// `+` helpers that sit on top of them.
//
// ToPrimitive (7.1.1) lives here, and every clause that calls it reaches it: `+`
// (13.15.3), ToString's own entry (`String(x)`, a template literal), ToNumber
// (7.1.4 step 1), the four relational operators (13.10.1), `==` against a
// primitive (7.2.14 steps 11-12) and a computed property key (7.1.19). It runs
// a user `valueOf`, a user `toString` or a `Symbol.toPrimitive`, so a caller
// must root everything it holds across the call and must sit under an IL op
// `il::canThrow` marks.
//
// `valueToString` — the static below — is the REMAINDER: ToString for a value
// that is already primitive, plus the two objects whose answer is a pure
// function of what they hold (a RegExp's source and flags, a pristine wrapper's
// internal slot). It is what `console.log` and `JSON.stringify` use, and an
// object reaching it is an internal error rather than a program error: those
// two have their own algorithms and must not run a user `toString` at all —
// `Op::Print` is on `il::canThrow`'s cannot-throw list and inspect holds raw
// heap pointers across every element it formats.
//
// The HINT is the thing to get right rather than the call: `'' + {}` is hint
// DEFAULT, `String({})` is hint STRING, `{} * 2` and `{} < 1` are hint NUMBER,
// and `o[{}]` is hint STRING again. Default and Number share an order (valueOf
// first) and String reverses it, so a site that passes the wrong one produces a
// plausible answer from the wrong method.

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <clocale>
#include <locale.h>
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <xlocale.h>
#endif

#include "abi/bronze_abi.h"
#include "runtime/bigint.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/gc.h"
#include "runtime/number_format.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/value.h"

namespace bronze::runtime {

// ToString of a small non-negative integer, which is what most numbers a
// program turns into text are: an id, a counter, a size in a cache key. One
// immortal string apiece, made the first time it is asked for, so the
// conversion is a load where it was a format and an allocation. Trivially
// destructible, and emptied with the arena that holds the strings
// (rtForgetSmallIntStrings).
constexpr uint32_t kSmallIntStringCount = 1024;
static thread_local StringHeader* t_smallIntStrings[kSmallIntStringCount];

Value rtSmallIntString(uint32_t n) {
    if (n >= kSmallIntStringCount) return Value::fromUndefined();
    StringHeader*& cell = t_smallIntStrings[n];
    if (cell == nullptr) {
        char buf[16];
        const size_t len = formatJsNumber(static_cast<double>(n), buf);
        cell = StringHeader::createFromUTF8InArena(rtArena(), std::string_view(buf, len));
    }
    return Value::fromString(cell);
}

void rtForgetSmallIntStrings() noexcept {
    for (StringHeader*& cell : t_smallIntStrings) cell = nullptr;
}

static Value valueToString(Value v) {
    if (v.isString()) return v;
    // A symbol does not coerce (ECMA-262 6.1.5.1: ToString of a Symbol throws a
    // TypeError). That is the whole reason the type is worth having — an
    // accidental stringification is loud instead of silently producing a name
    // no other symbol would have produced. `sym.toString()` and `String(sym)`
    // are the two ways to ask for the text, and both spell it out.
    //
    // Thrown rather than fatal, and CATCHABLE: `"" + sym` lowers to a dynamic
    // add, which `il::canThrow` marks, so a surrounding `catch` takes it.
    if (v.isSymbol()) {
        rtThrowTypeError("Cannot convert a Symbol value to a string");
    }
    // 6.1.6.2.20 BigInt::toString, which — unlike ToNumber above — is total:
    // `String(1n)`, `"" + 1n` and `` `${1n}` `` are the digits with no suffix,
    // where console.log prints `1n`. The two really are different formats and
    // node draws the same line.
    if (v.isBigInt()) return rtMakeString(rtBigIntToString(v, 10));
    char buf[64];
    if (v.isNumber()) {
        const double d = v.asNumber();
        // -0 is "0" (6.1.6.1.20), and it is the cell 0 here as well.
        if (d >= 0.0 && d < static_cast<double>(kSmallIntStringCount)) {
            const auto n = static_cast<uint32_t>(d);
            if (static_cast<double>(n) == d) return rtSmallIntString(n);
        }
        size_t len = formatJsNumber(d, buf);
        return rtMakeString(std::string_view(buf, len));
    }
    if (v.isInt32()) {
        size_t len = formatJsNumber(static_cast<double>(static_cast<int32_t>(v.payload())), buf);
        return rtMakeString(std::string_view(buf, len));
    }
    const char* literal = nullptr;
    if (v.isBool()) {
        literal = v.asBool() ? "true" : "false";
    } else if (v.isNull()) {
        literal = "null";
    } else if (v.isUndefined()) {
        literal = "undefined";
    } else if (rtIsRegExp(v)) {
        // A RegExp, whose `toString` is a pure function of its source and flags
        // (22.2.6.13) — so `console.log` and `JSON.stringify`, the two callers
        // that must not run user code, can still name one. A program's `'' +
        // /a/g` does not come here: it runs the real algorithm and finds
        // 22.2.6.13 on the prototype.
        return rtMakeString(rtRegExpText(v));
    } else if (Value prim; rtWrapperPrimitive(v, prim)) {
        // A primitive WRAPPER, for the same two callers: OrdinaryToPrimitive
        // would call `valueOf`, and for a PRISTINE wrapper that call answers
        // exactly the internal slot — so the answer is available without
        // running anything. A wrapper whose `valueOf` the program replaced is
        // named by `rtWrapperPrimitive` rather than answered wrongly.
        return valueToString(prim);
    } else {
        // ToString's step 1 is ToPrimitive, and every entry point that performs
        // it — `rtValueToString`, `rtToStringValue`, `bronze_dynamic_add` — has
        // already run it before calling here. So an object at this point came
        // from a caller that is NOT allowed to: `console.log` (whose `Op::Print`
        // is on `il::canThrow`'s cannot-throw list, and whose inspect walk holds
        // raw heap pointers) or `JSON.stringify`, which has its own algorithm in
        // 25.5.2 and must not borrow this one. Reaching it is a bug in this
        // file's own layering rather than something a program did.
        fatal("internal: ToString of an object below ToPrimitive (7.1.17 step 1 runs it, and "
              "every entry point here does; console.log and JSON.stringify have their own "
              "algorithms and must not reach this one)");
    }
    return Value::fromString(StringHeader::createFromUTF8(rtHeap(), literal));
}

Value rtMakeString(std::string_view utf8) {
    if (utf8.empty()) {
        return Value::fromString(StringHeader::emptyInArena(rtArena()));
    }
    if (utf8.size() == 1 && static_cast<unsigned char>(utf8[0]) < 0x80) {
        return Value::fromString(
            StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(utf8[0])));
    }
    return Value::fromString(StringHeader::createFromUTF8(rtHeap(), utf8));
}

// ECMA-262 7.1.17 ToString for a value that arrives as raw bits rather than
// through a root the caller already holds. Step 1 is ToPrimitive with hint
// STRING, so a user `toString` runs — which is what makes `new Error(obj)`,
// `"ab".replace(obj, r)` and `Symbol(obj)` say what the object says.
//
// The primitive case does not root at all: nothing before the conversion can
// collect, so `String(5)` costs exactly what it did.
Value rtValueToString(Value v) {
    if (!v.isObject()) return valueToString(v);
    Rooted<Value> input{v};
    return rtToStringValue(input);
}

// ECMA-262 7.1.1 ToPrimitive, with 7.1.1.1 OrdinaryToPrimitive under it.
//
// A primitive is already one and is returned untouched, which is the whole of
// step 1 for every value that is not an object.
//
// STEP 2 is `GetMethod(input, @@toPrimitive)`, and it comes FIRST: an object
// that defines `Symbol.toPrimitive` never has `valueOf` or `toString` called at
// all, and the hint it receives is the hint this call was made with, spelled as
// one of the three strings 7.1.1 names. The lookup is an ordinary property read
// through the prototype chain, so an inherited one is found.
//
// The HINT decides only the order of the two calls, and getting it backwards is
// the classic bug: `'' + {}` is hint DEFAULT (13.15.3 asks for no hint at all
// and decides on Strings afterwards) while `String({})` is hint STRING, and the
// two reach "[object Object]" by opposite routes. Default and number are the
// same order, which is why 7.1.1.1 takes them together.
//
// Step 3's TypeError is thrown rather than fataled: the clause names it, every
// caller sits under an IL op `il::canThrow` marks, and a program can catch it.
Value rtToPrimitive(Rooted<Value>& input, ToPrimitiveHint hint) {
    if (!input.get().isObject()) return input.get();

    // 7.1.1 step 2: check for @@toPrimitive method
    {
        Rooted<Value> toPrimKey{Value::fromSymbol(rtSymbolToPrimitive())};
        Rooted<Value> exoticToPrim{
            Value(bronze_elem_get(input.get().rawBits(), toPrimKey.get().rawBits()))};
        if (!exoticToPrim.get().isUndefined() && !exoticToPrim.get().isNull()) {
            if (!rtIsCallableValue(exoticToPrim.get())) {
                rtThrowTypeError("Symbol.toPrimitive is not a function");
                return Value::fromUndefined();
            }
            const char* hintStr = (hint == ToPrimitiveHint::String) ? "string"
                                : (hint == ToPrimitiveHint::Number) ? "number"
                                : "default";
            Rooted<Value> hintVal{rtMakeString(hintStr)};
            const uint64_t args[1] = {hintVal.get().rawBits()};
            Rooted<Value> result{Value(bronze_dynamic_call(
                exoticToPrim.get().rawBits(), input.get().rawBits(), 1, args))};
            if (result.get().isObject()) {
                rtThrowTypeError("Cannot convert object to primitive value");
                return Value::fromUndefined();
            }
            return result.get();
        }
    }

    return rtOrdinaryToPrimitive(input, hint);
}

// 7.1.1.1 OrdinaryToPrimitive, on its own so that the ONE caller which must
// skip step 2 above can reach it: `Date.prototype[Symbol.toPrimitive]`
// (21.4.4.45) is defined as a call to this, and going through `rtToPrimitive`
// would find itself and recurse forever. Every other caller wants the whole
// algorithm and asks for it above.
Value rtOrdinaryToPrimitive(Rooted<Value>& input, ToPrimitiveHint hint) {
    // 7.1.1.1 step 1/2: "string" tries toString then valueOf, and both other
    // hints try valueOf then toString.
    const char* order[2] = {"valueOf", "toString"};
    if (hint == ToPrimitiveHint::String) {
        order[0] = "toString";
        order[1] = "valueOf";
    }
    for (const char* name : order) {
        Rooted<Value> key{rtMakeString(name)};
        // Through the ordinary property path, so the method is whatever the
        // receiver's chain really answers — a program's own `toString`, an
        // inherited one, or `Object.prototype`'s. It is also where an
        // unimplemented member of a nearer prototype is refused BY NAME, which
        // is how `'' + [1, 2]` reports that `Array.prototype.toString` is not
        // built instead of answering "[object Array]" — a wrong answer that
        // would have looked right.
        Rooted<Value> method{Value(bronze_elem_get(input.get().rawBits(), key.get().rawBits()))};
        // Step 3.a is IsCallable, and a non-callable member is SKIPPED rather
        // than an error: `{ toString: 1 }` falls through to `valueOf`.
        if (!method.get().isObject() ||
            method.get().asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
            continue;
        }
        Rooted<Value> result{
            Value(bronze_dynamic_call(method.get().rawBits(), input.get().rawBits(), 0, nullptr))};
        if (!result.get().isObject()) return result.get();
    }
    rtThrowTypeError("Cannot convert object to primitive value");
    return Value::fromUndefined();
}

// ToString (7.1.17) at its own entry: the conversion a program spells, rather
// than the one the runtime performs on a value it already knows is primitive.
// Step 1 is ToPrimitive with hint STRING, and everything after it is
// `valueToString`.
Value rtToStringValue(Rooted<Value>& v) {
    Rooted<Value> prim{rtToPrimitive(v, ToPrimitiveHint::String)};
    return valueToString(prim.get());
}

// ECMA-262 7.1.19 ToPropertyKey: ToPrimitive with hint STRING, and then ToString
// UNLESS the result is a Symbol — a symbol already is a property key, and
// running ToString on one is the TypeError that would turn `o[sym]` into a
// throw. That exception is why this is not simply `rtToStringValue`.
//
// A value that is not an object is handed back UNTOUCHED rather than
// stringified here, so `a[0]` still reaches the element fast paths with a
// number in hand. The conversion those paths need is `rtElemKeyAsString`
// (rt_key.cpp), which is the rest of step 2 for the primitives; this function's
// whole job is to make sure an object never gets that far.
Value rtToPropertyKey(Rooted<Value>& key) {
    if (!key.get().isObject()) return key.get();
    Rooted<Value> prim{rtToPrimitive(key, ToPrimitiveHint::String)};
    if (prim.get().isSymbol()) return prim.get();
    return valueToString(prim.get());
}

namespace {

void appendCodePoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

}  // namespace

std::string rtUtf8Chars(const StringHeader* s) {
    std::string out;
    const uint32_t len = s->getLength();
    if (s->isLatin1()) {
        const char* data = s->latin1Data();
        for (uint32_t i = 0; i < len; ++i) {
            appendCodePoint(out, static_cast<unsigned char>(data[i]));
        }
        return out;
    }
    const uint16_t* u16 = s->utf16Data();
    for (uint32_t i = 0; i < len; ++i) {
        uint32_t cp = u16[i];
        // A well-formed surrogate pair is one code point; a lone surrogate is
        // encoded as itself, which is what a JS string is allowed to hold.
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            const uint32_t low = u16[i + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            }
        }
        appendCodePoint(out, cp);
    }
    return out;
}

std::string rtAsciiChars(const StringHeader* s) {
    std::string out;
    const uint32_t len = s->getLength();
    out.reserve(len);
    if (s->isLatin1()) {
        const char* data = s->latin1Data();
        for (uint32_t i = 0; i < len; ++i) {
            unsigned char c = static_cast<unsigned char>(data[i]);
            out.push_back(c < 0x80 ? static_cast<char>(c) : '\xFF');
        }
        return out;
    }
    const uint16_t* data = s->utf16Data();
    for (uint32_t i = 0; i < len; ++i) {
        out.push_back(data[i] < 0x80 ? static_cast<char>(data[i]) : '\xFF');
    }
    return out;
}

// ECMA-262 StringNumericLiteral: leading/trailing whitespace is stripped, the
// empty string is 0, `Infinity` is spelled out, the three radix prefixes are
// unsigned, and anything the whole of which is not consumed is NaN.
// Deliberately NOT std::strtod: that accepts `0x` forms with a sign, `nan`,
// and locale decimal points, none of which JS does.
static bool isEcmaWhitespace(uint16_t u) {
    switch (u) {
        case 0x0009: case 0x000A: case 0x000B: case 0x000C: case 0x000D:
        case 0x0020: case 0x00A0: case 0x1680: case 0x2028: case 0x2029:
        case 0x202F: case 0x205F: case 0x3000: case 0xFEFF:
            return true;
        default:
            return u >= 0x2000 && u <= 0x200A;
    }
}

std::string rtNumericChars(const StringHeader* s) {
    std::string out;
    const uint32_t len = s->getLength();
    out.reserve(len);
    const bool latin1 = s->isLatin1();
    const char* narrow = latin1 ? s->latin1Data() : nullptr;
    const uint16_t* wide = latin1 ? nullptr : s->utf16Data();
    for (uint32_t i = 0; i < len; ++i) {
        const uint16_t u = latin1 ? static_cast<unsigned char>(narrow[i]) : wide[i];
        if (u < 0x80) out.push_back(static_cast<char>(u));
        else out.push_back(isEcmaWhitespace(u) ? ' ' : '\xFF');
    }
    return out;
}

// The common spelling, read in place: a Latin-1 string of an optional sign,
// at most 15 decimal digits and at most one '.', nothing else (no
// whitespace, exponent or radix prefix). The digits are an integer m < 10^15
// < 2^53 and the point scales by 10^k with k <= 15, both exact doubles, so
// m / 10^k is the one correctly rounded division (Clinger's fast path) and
// the answer strtod gives. Anything else answers false and takes the full
// StringNumericLiteral below.
static bool simpleDecimal(const StringHeader* s, double& out) {
    if (!s->isLatin1()) return false;
    const uint32_t len = s->getLength();
    if (len == 0 || len > 17) return false;
    const auto* c = reinterpret_cast<const unsigned char*>(s->latin1Data());
    uint32_t i = 0;
    const bool negative = c[0] == '-';
    if (c[0] == '-' || c[0] == '+') ++i;
    uint64_t mantissa = 0;
    uint32_t digits = 0;
    int32_t scale = -1;  // digits after the point, once one is seen
    for (; i < len; ++i) {
        const unsigned char ch = c[i];
        if (ch >= '0' && ch <= '9') {
            mantissa = mantissa * 10 + (ch - '0');
            ++digits;
            if (scale >= 0) ++scale;
        } else if (ch == '.' && scale < 0) {
            scale = 0;
        } else {
            return false;
        }
    }
    if (digits == 0 || digits > 15) return false;
    static constexpr double kPow10[] = {1e0, 1e1, 1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                                        1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15};
    double v = static_cast<double>(mantissa);
    if (scale > 0) v /= kPow10[scale];
    out = negative ? -v : v;
    return true;
}

static double stringToNumber(const StringHeader* s) {
    if (!s) return 0.0;
    if (double fast; simpleDecimal(s, fast)) return fast;
    const uint32_t len = s->getLength();
    uint32_t begin = 0;
    while (begin < len && isEcmaWhitespace(s->charCodeAt(begin))) {
        ++begin;
    }
    if (begin == len) return 0.0;
    uint32_t end = len;
    while (end > begin && isEcmaWhitespace(s->charCodeAt(end - 1))) {
        --end;
    }
    std::string body;
    body.reserve(end - begin);
    for (uint32_t i = begin; i < end; ++i) {
        uint16_t c = s->charCodeAt(i);
        if (c > 0x7F) return std::numeric_limits<double>::quiet_NaN();
        body.push_back(static_cast<char>(c));
    }
    if (body.empty()) return 0.0;

    if (body.size() > 2 && body[0] == '0') {
        int base = 0;
        switch (body[1]) {
            case 'x': case 'X': base = 16; break;
            case 'o': case 'O': base = 8; break;
            case 'b': case 'B': base = 2; break;
            default: break;
        }
        if (base != 0) {
            uint64_t magnitude = 0;
            auto [ptr, ec] = std::from_chars(body.data() + 2, body.data() + body.size(),
                                             magnitude, base);
            if (ec != std::errc{} || ptr != body.data() + body.size()) {
                return std::numeric_limits<double>::quiet_NaN();
            }
            return static_cast<double>(magnitude);
        }
    }

    std::string_view digits = body;
    double sign = 1.0;
    if (digits.front() == '+' || digits.front() == '-') {
        sign = digits.front() == '-' ? -1.0 : 1.0;
        digits.remove_prefix(1);
    }
    if (digits == "Infinity") return sign * std::numeric_limits<double>::infinity();
    if (digits.empty()) return std::numeric_limits<double>::quiet_NaN();

    char first = digits[0];
    if (first == '.') {
        if (digits.size() < 2 || digits[1] < '0' || digits[1] > '9') {
            return std::numeric_limits<double>::quiet_NaN();
        }
    } else if (first < '0' || first > '9') {
        return std::numeric_limits<double>::quiet_NaN();
    }
    for (char c : digits) {
        if (c == 'p' || c == 'P' || c == 'x' || c == 'X') {
            return std::numeric_limits<double>::quiet_NaN();
        }
    }

    std::string str(digits);
    char* endptr = nullptr;
    errno = 0;
#if defined(_WIN32)
    static _locale_t c_loc = _create_locale(LC_ALL, "C");
    double magnitude = _strtod_l(str.c_str(), &endptr, c_loc);
#elif defined(__APPLE__)
    double magnitude = strtod_l(str.c_str(), &endptr, NULL);
#else
    static locale_t c_loc = newlocale(LC_ALL_MASK, "C", nullptr);
    double magnitude = strtod_l(str.c_str(), &endptr, c_loc);
#endif
    if (endptr != str.c_str() + str.size()) {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return sign * magnitude;
}

// ECMA-262 7.1.4 ToNumber, entire.
//
// A PRIMITIVE costs what it always did: no root, no allocation, no call. That
// half of the contract is load-bearing — `rtToNumber` is the conversion every
// builtin runs on its numeric arguments, and several of them hold a raw view or
// element pointer across it — so the allocating half is confined to the one tag
// that can reach it, and every caller that can be handed an OBJECT has been
// re-rooted (rt_prop_write.cpp's typed-array writes are the ones that had to
// move).
//
// A Symbol THROWS rather than fatals: 6.1.5.1 makes ToNumber of a Symbol a
// TypeError, and a program is entitled to catch it. That is what forced
// `Op::Unbox` and `Op::ToInt32` off `il::canThrow`'s cannot-throw list — the
// unbox is generated code's only numeric coercion, and a pass that moved it
// out of its protected block would carry the throw past the `catch` that
// should take it.
double rtToNumber(Value v) {
    if (v.isNumber()) return v.asNumber();
    if (v.isInt32()) return static_cast<double>(static_cast<int32_t>(v.payload()));
    if (v.isBool()) return v.asBool() ? 1.0 : 0.0;
    if (v.isNull()) return 0.0;
    if (v.isUndefined()) return std::numeric_limits<double>::quiet_NaN();
    if (v.isString()) return stringToNumber(v.asString<StringHeader>());
    if (v.isSymbol()) {
        rtThrowTypeError("Cannot convert a Symbol value to a number");
        return std::numeric_limits<double>::quiet_NaN();
    }
    // 7.1.4's BigInt row is a TypeError, and it is why `+1n`, `Math.abs(1n)`
    // and `1n | 0` all throw where `Number(1n)` converts: ToNumber refuses,
    // and 21.1.1.1's explicit conversion is a different operation with its own
    // rounding (6.1.6.2's ℝ -> Number). Catchable for the same reason the
    // Symbol row above is.
    if (v.isBigInt()) {
        rtThrowTypeError("Cannot convert a BigInt value to a number");
        return std::numeric_limits<double>::quiet_NaN();
    }
    if (!v.isObject()) return std::numeric_limits<double>::quiet_NaN();
    // Step 1: ToPrimitive with hint NUMBER, so `valueOf` is asked before
    // `toString` and a `Symbol.toPrimitive` before either. The result is a
    // primitive or the algorithm threw, so the recursion is one level deep.
    //
    // A primitive WRAPPER comes through here too rather than through
    // `rtWrapperPrimitive`'s internal-slot shortcut, which is the point: a
    // `new Number(1)` whose `valueOf` the program replaced answers with the
    // replacement, where reading the slot would have quietly ignored it.
    Rooted<Value> input{v};
    Rooted<Value> prim{rtToPrimitive(input, ToPrimitiveHint::Number)};
    return rtToNumber(prim.get());
}

// A canonical array index: the decimal form must round-trip, so "0" and "42"
// qualify while "01", "1.0", "-1" and " 1" are ordinary string keys.
bool rtIsIntegerLikeKey(std::string_view key, uint32_t& out) {
    if (key.empty() || key.size() > 10) return false;
    if (key.size() > 1 && key[0] == '0') return false;
    uint64_t v = 0;
    for (char c : key) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    if (v > 4294967294ull) return false;  // 2^32-2, the last array index
    out = static_cast<uint32_t>(v);
    return true;
}

extern "C" {

// 7.1.17 ToString, the one a template substitution lowers to (13.2.8.6). It is
// the ONLY generated-code entry point that runs ToPrimitive on its own — every
// other conversion helper here takes a value it may assume is already primitive
// — which is why it is a helper of its own rather than an `Add` with an empty
// string on the left.
uint64_t bronze_to_string(uint64_t bits) {
    recordHelperCall("bronze_to_string");
    // A primitive converts with no ToPrimitive to run and nothing to root.
    if (const Value prim(bits); !prim.isObject()) return valueToString(prim).rawBits();
    Rooted<Value> v{Value(bits)};
    return rtToStringValue(v).rawBits();
}

uint64_t bronze_box_f64(double v) { return Value::fromDouble(v).rawBits(); }

// A Number has one box, the double's bits: an int32 is boxed as its double.
uint64_t bronze_box_i32(int32_t v) { return Value::fromDouble(static_cast<double>(v)).rawBits(); }

uint64_t bronze_box_bool(bool v) { return Value::fromBool(v).rawBits(); }

uint64_t bronze_box_str(const char* s) {
    if (!s) return Value::fromUndefined().rawBits();
    return rtMakeString(std::string_view(s)).rawBits();
}

uint64_t bronze_box_str_key(uint32_t keyIndex) {
    // The ARENA key header itself — the same immortal object every evaluation
    // of the literal, and the same identity discipline rtKeyAsValue states
    // for enumeration keys: a JS string has no observable identity, so the
    // aliasing is invisible, while what it buys is not. Every string literal
    // boxes through here (a `Box` of a key string constant, il_lowering.h), so
    // this is what makes `uniforms['modelViewMatrix']` present the SAME key
    // object forever — the computed-read cache's identity latch hits inline,
    // and the latch word points outside the movable reservation, surviving
    // the per-collection ident sweep — and it deletes a heap allocation per
    // literal evaluation besides. Registration interned the header eagerly
    // (bronze_register_key_string), so the fallback is unreachable for any
    // index generated code can hold; it stays because this is ABI surface.
    if (StringHeader* header = rtKeyHeader(keyIndex)) {
        return Value::fromString(header).rawBits();
    }
    return bronze_box_str(rtKeyString(keyIndex).c_str());
}

extern "C" uint64_t bronze_find_interned_string(uint64_t sBits) {
    const Value v(sBits);
    if (!v.isString()) return sBits;
    const StringHeader* s = v.asString<StringHeader>();
    if (s->isInterned()) return sBits;
    StringHeader* found = StringHeader::findInternedInArena(rtArena(), s);
    return found ? Value::fromString(found).rawBits() : Value::fromHole().rawBits();
}

double bronze_unbox_f64(uint64_t bits) {
    // Generated code's only numeric coercion, and it is exactly ToNumber
    // (7.1.4) — the same function the builtins already call, rather than a
    // second, smaller one that agreed with it on four tags and diverged on the
    // rest. It had its own copy that fataled on a string, so `+"5"` and
    // `o.k = "5", o.k--` were hard errors while `Number("5")` next to them was
    // 5, and an int32-tagged value fell all the way through to the fatal.
    //
    // An OBJECT operand runs ToPrimitive here, which is a call into user code
    // from an unbox — the reason `il::canThrow` had to admit `Op::Unbox`. The
    // operand needs no root of its own: it is the only live value this helper
    // has, and the caller's is a frame slot the collector updates.
    return rtToNumber(Value(bits));
}

int32_t bronze_unbox_i32(uint64_t bits) {
    Value v(bits);
    if (v.isInt32()) return static_cast<int32_t>(v.payload());
    // ToInt32 and not a C cast: casting a double outside the int32 range is
    // undefined behaviour in C++, and the language answers a WRAPAROUND modulo
    // 2^32 there (`4294967296 | 0` is 0, `2147483648 | 0` is -2147483648).
    // The inlined fast path at the call site sends exactly those values here
    // for the same reason.
    if (v.isNumber()) return bronze_to_int32_f64(v.asNumber());
    if (v.isBool()) return v.asBool() ? 1 : 0;
    return 0;
}

bool bronze_truthy(uint64_t bits) {
    Value v(bits);
    if (v.isUndefined() || v.isNull() || v.isHole()) return false;
    if (v.isBool()) return v.asBool();
    if (v.isNumber()) {
        double d = v.asNumber();
        return (d != 0.0) && !std::isnan(d);
    }
    if (v.isInt32()) return static_cast<int32_t>(v.payload()) != 0;
    if (v.isString()) {
        StringHeader* str = v.asString<StringHeader>();
        return str && (str->getLength() > 0);
    }
    // 7.1.2's BigInt row: 0n is the ONE falsy BigInt, exactly as 0 is the one
    // falsy integer Number.
    if (v.isBigInt()) return !rtBigIntValue(v).isZero();
    return true;
}

bool bronze_unbox_bool(uint64_t bits) { return bronze_truthy(bits); }

const char* bronze_unbox_str(uint64_t bits) {
    Value v = Value::fromRawBits(bits);
    if (!v.isString()) {
        v = rtValueToString(v);
    }
    const StringHeader* s = v.asString<StringHeader>();
    if (!s) return "";
    thread_local std::string s_storage[16];
    thread_local size_t s_idx = 0;
    size_t idx = s_idx++ & 15;
    s_storage[idx] = rtUtf8Chars(s);
    return s_storage[idx].c_str();
}

bool bronze_is_nullish(uint64_t bits) {
    Value v(bits);
    return v.isNull() || v.isUndefined() || v.isHole();
}

// The two facts generated code's inline `===` is built on, asserted where the
// helper it stands in front of lives (il_lowering_ops.cpp's StrictEq).
//
// `aBits == bBits` decides every value in the model EXCEPT a string and a
// BigInt: those two are the only rows below that can answer true for
// different bits, so an inline arm that refuses exactly those two tags and
// answers `false` for everything else is this function, minus the call.
static_assert(BRONZE_ABI_TAG_STRING == static_cast<uint16_t>(Tag::String));
static_assert(BRONZE_ABI_TAG_BIGINT == static_cast<uint16_t>(Tag::BigInt));
// And the number range is BELOW every tag, so a number's top sixteen bits can
// never be mistaken for either of them.
static_assert(BRONZE_ABI_NUMBER_MAX_BITS <
              (static_cast<uint64_t>(BRONZE_ABI_TAG_STRING) << BRONZE_ABI_VALUE_TAG_SHIFT));

bool bronze_strict_eq(uint64_t aBits, uint64_t bBits) {
    NoGcScope noGc;
    // The attribution for this chunk's fast/slow split: with the inline arms
    // emitted, the only `===` that arrives here has a String or a BigInt on
    // the left, so this count IS the residue.
    recordHelperCall("bronze_strict_eq");
    Value a(aBits);
    Value b(bBits);
    if (a.isNumber() && b.isNumber()) {
        return a.asNumber() == b.asNumber();  // NaN !== NaN, +0 === -0
    }
    if (a.isString() && b.isString()) {
        if (aBits == bBits) return true;
        const auto* sa = a.asString<StringHeader>();
        const auto* sb = b.asString<StringHeader>();
        if ((sa->header.flags & sb->header.flags & StringHeader::kInternedFlag) != 0) return false;
        return sa->equals(*sb);
    }
    // 7.2.15 step 2's BigInt row is BigInt::equal, which compares MATHEMATICAL
    // values — so `===` on two BigInts is value equality and not the pointer
    // compare below, and `0n === -0n` is true because there is only one zero
    // (bignum.cpp's `trim` says why). A BigInt against a Number is false with
    // no comparison at all: step 1 makes different types unequal, which is the
    // whole of `10n === 10` being false where `10n == 10` is true.
    if (a.isBigInt() && b.isBigInt()) {
        return rtCompareBigInts(a, b) == 0;
    }
    // Same tag + same payload: bools, null, undefined, object identity.
    // Different tags can never be strictly equal.
    return aBits == bBits;
}

BRONZE_NOINLINE static uint64_t concatStringAndNumber(Value strVal, double num, bool strFirst) {
    char buf[64];
    const size_t numLen = formatJsNumber(num, buf);
    const auto* s = strVal.asString<StringHeader>();
    const uint32_t sLen = s->length;
    if (sLen == 0) {
        return rtMakeString(std::string_view(buf, numLen)).rawBits();
    }
    if (s->isLatin1() && sLen + numLen < StringHeader::kViewMinLength) {
        const uint32_t totalLen = sLen + static_cast<uint32_t>(numLen);
        const size_t payloadBytes = sizeof(uint32_t) + sizeof(uint32_t) + totalLen + 1;
        auto finish = [&](StringHeader* res, const StringHeader* liveS) {
            res->length = totalLen;
            res->flags = 0;
            char* dst = res->latin1Data();
            if (strFirst) {
                std::memcpy(dst, liveS->latin1Data(), sLen);
                std::memcpy(dst + sLen, buf, numLen);
            } else {
                std::memcpy(dst, buf, numLen);
                std::memcpy(dst + numLen, liveS->latin1Data(), sLen);
            }
            dst[totalLen] = '\0';
            return Value::fromString(res).rawBits();
        };
        if (HeapObjectHeader* h = rtHeap().tryAllocateLeafUninitialized(payloadBytes, Tag::String)) {
            return finish(reinterpret_cast<StringHeader*>(h), s);
        }
        if (s->isArena()) {
            HeapObjectHeader* h = rtHeap().allocateLeafUninitialized(payloadBytes, Tag::String);
            return finish(reinterpret_cast<StringHeader*>(h), s);
        }
        Rooted<Value> sRoot{strVal};
        HeapObjectHeader* h = rtHeap().allocateLeafUninitialized(payloadBytes, Tag::String);
        return finish(reinterpret_cast<StringHeader*>(h), sRoot.get().asString<StringHeader>());
    }
    Rooted<Value> aRoot{strFirst ? strVal : Value::fromDouble(num)};
    Rooted<Value> bRoot{strFirst ? Value::fromDouble(num) : strVal};
    if (!aRoot.get().isString()) aRoot.set(rtMakeString(std::string_view(buf, numLen)));
    if (!bRoot.get().isString()) bRoot.set(rtMakeString(std::string_view(buf, numLen)));
    return StringHeader::concat(rtHeap(), aRoot, bRoot).rawBits();
}

static inline void copyLatin1Small(char* dst, const char* src, uint32_t n) {
    if (n > 16) {
        std::memcpy(dst, src, n);
    } else if (n >= 8) {
        uint64_t a, b;
        std::memcpy(&a, src, 8);
        std::memcpy(&b, src + n - 8, 8);
        std::memcpy(dst, &a, 8);
        std::memcpy(dst + n - 8, &b, 8);
    } else if (n >= 4) {
        uint32_t a, b;
        std::memcpy(&a, src, 4);
        std::memcpy(&b, src + n - 4, 4);
        std::memcpy(dst, &a, 4);
        std::memcpy(dst + n - 4, &b, 4);
    } else if (n > 0) {
        dst[0] = src[0];
        dst[n / 2] = src[n / 2];
        dst[n - 1] = src[n - 1];
    }
}

BRONZE_NOINLINE static uint64_t stringConcatTwoStringsSlow(uint64_t aBits, uint64_t bBits) {
    Rooted<Value> aRoot{Value(aBits)};
    Rooted<Value> bRoot{Value(bBits)};
    return StringHeader::concat(rtHeap(), aRoot, bRoot).rawBits();
}

BRONZE_NOINLINE static uint64_t stringConcatGenericSlow(uint64_t aBits, uint64_t bBits) {
    Rooted<Value> aRoot{Value(aBits)};
    Rooted<Value> bRoot{Value(bBits)};
    if (!aRoot.get().isString()) aRoot.set(valueToString(aRoot.get()));
    if (!bRoot.get().isString()) bRoot.set(valueToString(bRoot.get()));
    return StringHeader::concat(rtHeap(), aRoot, bRoot).rawBits();
}

static uint64_t stringConcatImpl(uint64_t aBits, uint64_t bBits) {
    const Value aVal(aBits);
    const Value bVal(bBits);
    if (aVal.isString() && bVal.isString()) {
        const auto* sA = aVal.asString<StringHeader>();
        const auto* sB = bVal.asString<StringHeader>();
        if (sA->length == 0) {
            if (sB->length == 1 && sB->isLatin1()) {
                return Value::fromString(StringHeader::latin1CharInArena(
                                             rtArena(), static_cast<uint8_t>(sB->latin1Data()[0])))
                    .rawBits();
            }
            if (!sB->isBuilder()) return bBits;
        }
        if (sB->length == 0) {
            if (sA->length == 1 && sA->isLatin1()) {
                return Value::fromString(StringHeader::latin1CharInArena(
                                             rtArena(), static_cast<uint8_t>(sA->latin1Data()[0])))
                    .rawBits();
            }
            if (!sA->isBuilder()) return aBits;
        }
        // Two sealed Latin-1 strings and room in the young window: nothing is
        // collected, so neither needs a root and the texts are copied straight
        // across (as bronze_concat_begin starts a chain).
        Heap& heap = rtHeap();
        const uint64_t total = static_cast<uint64_t>(sA->length) + sB->length;
        if (sA->isLatin1() && sB->isLatin1() && !sA->isBuilder() && !sB->isBuilder() &&
            total < StringHeader::kViewMinLength) {
            if (HeapObjectHeader* h = heap.tryAllocateLeafUninitialized(
                    2 * sizeof(uint32_t) + static_cast<size_t>(total) + 1, Tag::String)) {
                auto* out = reinterpret_cast<StringHeader*>(h);
                out->header.flags = 0;
                out->length = static_cast<uint32_t>(total);
                out->flags = 0;
                char* text = out->latin1Data();
                copyLatin1Small(text, sA->latin1Data(), sA->length);
                copyLatin1Small(text + sA->length, sB->latin1Data(), sB->length);
                text[total] = '\0';
                return Value::fromString(out).rawBits();
            }
        }
        if (sA->isView() && sA->isLatin1() && sB->isLatin1() && !sB->isBuilder()) {
            auto* buf = const_cast<StringHeader*>(sA->storage());
            if (buf->length == sA->length && buf->isLatin1() &&
                sB->length <= buf->capacity() - sA->length) {
                if (HeapObjectHeader* h =
                        heap.tryAllocateCellUninitialized(2 * sizeof(uint32_t) + sizeof(Value), Tag::String)) {
                    const uint32_t lenA = sA->length;
                    const uint32_t lenB = sB->length;
                    const uint32_t newLen = lenA + lenB;
                    char* dst = buf->latin1Data();
                    copyLatin1Small(dst + lenA, sB->latin1Data(), lenB);
                    dst[newLen] = '\0';
                    buf->length = newLen;
                    auto* v = reinterpret_cast<StringHeader*>(h);
                    v->header.flags = StringHeader::kViewFlag;
                    v->length = newLen;
                    v->flags = 0;
                    *reinterpret_cast<Value*>(v + 1) = Value::fromString(buf);
                    return Value::fromString(v).rawBits();
                }
            }
        }
        return stringConcatTwoStringsSlow(aBits, bBits);
    }
    if (aVal.isString() && (bVal.isNumber() || bVal.isInt32())) {
        const double num = bVal.isNumber()
                               ? bVal.asNumber()
                               : static_cast<double>(static_cast<int32_t>(bVal.payload()));
        return concatStringAndNumber(aVal, num, /*strFirst=*/true);
    }
    if ((aVal.isNumber() || aVal.isInt32()) && bVal.isString()) {
        const double num = aVal.isNumber()
                               ? aVal.asNumber()
                               : static_cast<double>(static_cast<int32_t>(aVal.payload()));
        return concatStringAndNumber(bVal, num, /*strFirst=*/false);
    }
    // BOTH operands are rooted before EITHER conversion runs. `valueToString`
    // of a number allocates, and an allocation moves every other live object
    // — including the second operand, whose raw bits are just a pointer until
    // something roots them. Converting a then b left b's pointer stale across
    // a's allocation, so `a.length + ":"` concatenated an empty string under
    // BRONZE_GC_STRESS.
    return stringConcatGenericSlow(aBits, bBits);
}

uint64_t bronze_string_concat(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_string_concat");
    return stringConcatImpl(aBits, bBits);
}

// 13.15.3 ApplyStringOrNumericBinaryOperator for `+`, in the order that clause
// states it — which is the whole subject of the function.
//
// ToPrimitive runs on BOTH operands FIRST, with no hint, and only then is the
// String test made. Testing the raw operands would put the decision before the
// conversion, and for an object that is the difference between `'' + {}` being
// "[object Object]" and being a number: `{}` is not a String, so the wrong
// order sends it to ToNumber and its own named refusal.
//
// No hint is not the same as hint string. `{ toString: () => 'T', valueOf: ()
// => 7 }` is 7 here and "T" under `String(...)`, because default order asks
// `valueOf` first — so `'' + o` and `String(o)` really do disagree, and they
// are meant to.
#if defined(__GNUC__) || defined(__clang__)
[[gnu::noinline]]
#endif
static uint64_t dynamicAddSlow(uint64_t aBits, uint64_t bBits) {
    Rooted<Value> aRoot{Value(aBits)};
    Rooted<Value> bRoot{Value(bBits)};
    if (!rtAddToPrimitives(aRoot, bRoot)) return Value::fromUndefined().rawBits();

    if (aRoot.get().isString() || bRoot.get().isString()) {
        return stringConcatImpl(aRoot.get().rawBits(), bRoot.get().rawBits());
    }
    return rtAddNonStringTail(aRoot, bRoot);
}

uint64_t bronze_dynamic_add(uint64_t aBits, uint64_t bBits) {
    recordHelperCall("bronze_dynamic_add");
    Value aVal(aBits);
    Value bVal(bBits);
    if ((aVal.isNumber() || aVal.isInt32()) && (bVal.isNumber() || bVal.isInt32())) {
        double a = aVal.isNumber() ? aVal.asNumber() : static_cast<double>(static_cast<int32_t>(aVal.payload()));
        double b = bVal.isNumber() ? bVal.asNumber() : static_cast<double>(static_cast<int32_t>(bVal.payload()));
        return Value::fromDouble(a + b).rawBits();
    }
    if (aVal.isBigInt() && bVal.isBigInt()) {
        return rtBigIntAdd(aVal, bVal).rawBits();
    }
    if ((aVal.isString() && (bVal.isString() || bVal.isNumber() || bVal.isInt32())) ||
        ((aVal.isNumber() || aVal.isInt32()) && bVal.isString())) {
        return stringConcatImpl(aBits, bBits);
    }
    return dynamicAddSlow(aBits, bBits);
}

}  // extern "C"

bool rtAddToPrimitives(Rooted<Value>& a, Rooted<Value>& b) {
    // Both are rooted by the caller before either conversion runs: ToPrimitive
    // can call user code, and a collection there moves the other operand out
    // from under any raw bits still being held.
    a.set(rtToPrimitive(a, ToPrimitiveHint::Default));
    b.set(rtToPrimitive(b, ToPrimitiveHint::Default));
    return true;
}

uint64_t rtAddNonStringTail(Rooted<Value>& a, Rooted<Value>& b) {
    // A symbol has no `+` at all: step 3 runs either ToString or ToNumeric, and
    // 6.1.5.1 makes both a TypeError for a Symbol — so the caller's string
    // branch covers `"" + sym` and this covers the rest.
    //
    // It is raised HERE rather than left to `rtToNumber` below so that the
    // message names the operator's own step: 13.15.3 step 3 is where a Symbol
    // operand of `+` fails, before either half of the addition is attempted.
    if (a.get().isSymbol() || b.get().isSymbol()) {
        rtThrowTypeError("Cannot convert a Symbol value to a number");
    }
    // Step 3's ToNumeric: a BigInt on either side means the pair must be two
    // BigInts, and this is BELOW the String branch on purpose — `"" + 1n` is
    // the string "1" and never a mixing error, because 13.15.3 decides on
    // Strings before it looks at numeric types at all.
    if (Value bigResult; rtBigIntBinary(BigIntOp::Add, a.get(), b.get(), bigResult)) {
        return bigResult.rawBits();
    }
    return Value::fromDouble(bronze_unbox_f64(a.get().rawBits()) +
                             bronze_unbox_f64(b.get().rawBits()))
        .rawBits();
}

Value rtPrimitiveToString(Value v) { return valueToString(v); }

}  // namespace bronze::runtime

extern "C" uint64_t bronze_to_property_key(uint64_t keyBits) {
    bronze::Rooted<bronze::Value> key{bronze::Value(keyBits)};
    return bronze::runtime::rtToPropertyKey(key).rawBits();
}
