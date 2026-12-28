// The global constructor OBJECTS: `Array`, `String`, `Boolean` and `Number`.
//
// This file is about the objects a bare name resolves to, which is a different
// thing from the prototype method tables in builtin_array.cpp and
// builtin_string.cpp — those answer "what can I call on a value?", this one
// answers "what does the identifier `Array` denote?". Keeping them apart is
// what stops one file from having to explain both.
//
// The interning mechanism is the typed arrays', unchanged and deliberately not
// re-invented: lowering's closed provided-globals list resolves the name to
// `global.get "<name>"`, `bronze_global_get` asks `rtGlobalConstructor` for it,
// and the answer is a `bronze_function_singleton` INTERNED ON THE CODE POINTER
// — so the bare name and `x.constructor` are the same object and `===` holds
// between them (`Array.isArray(x) ?...: x.constructor === Array` is ordinary
// JS, and three.js writes both spellings).
//
// One distinct C function per constructor is therefore load-bearing: two
// constructors sharing a body with a kind parameter would intern to ONE object
// and `Array === String` would be true.
//
// `Array.fromAsync` is builtin_array_from_async.cpp's: it is the one member
// here that suspends, and its state machine is a file's worth on its own. The
// construct-through-`this` protocol the three `Array` statics share is
// builtin_constructors_internal.h's.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_constructors_internal.h"
#include "runtime/call_out.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/iterator.h"
#include "runtime/native_base.h"
#include "runtime/number_format.h"
#include "runtime/proxy.h"
#include "runtime/integrity.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

using namespace ctor_internal;

namespace {

// ---- Array (23.1) -----------------------------------------------------------

// A dense array costs eight bytes per element, so a length the specification
// allows is not thereby a length this heap can hold. Refused BEFORE the
// allocation, so `std::bad_alloc` never unwinds out of a helper generated code
// called — the same rule a byte store follows. False means it threw.
bool arrayLengthFits(uint32_t n) {
    const size_t bytes = static_cast<size_t>(n) * sizeof(Value);
    if (bytes + 64 >= Heap::kMaxObjectBytes) {
        rtThrowRangeError("Array allocation failed: " + std::to_string(n) +
                          " elements does not fit in the heap");
        return false;
    }
    return true;
}

// 23.1.1.1. The array this fills is the RECEIVER when there is one:
// ArrayCreate's proto argument comes from NewTarget, and bronze performs that
// allocation at the one site every `new` goes through, so `new Array(3)` and
// `new (class extends Array)(3)` both arrive here with the array already made
// and only its contents left to write. `Array(3)` without `new` has no
// receiver — the language allows the call form (step 1 defaults NewTarget to
// the active function) — and builds one.
uint64_t arrayConstructor(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> out{Value(thisBits)};
    if (!rtIsNativeConstructReceiver(out.get())) out.set(newEmptyArray());
    // 23.1.1.1 step 3: ONE argument that is a number is a LENGTH, and every
    // other shape is an element list. So `new Array(3)` has length 3 and
    // `new Array("3")` has length 1, and `new Array(3, 4)` has length 2.
    if (args.count() == 1 && args[0].isNumber()) {
        const double len = args[0].asNumber();
        // Step 3.b: the length has to survive a round trip through a uint32, or
        // it was never an array length. NaN, a negative, a fraction and 2^32
        // all fail this and all raise the same RangeError the specification
        // names.
        if (!(len >= 0.0) || len > 4294967295.0 || std::floor(len) != len) {
            return rtThrowRangeError("Invalid array length").rawBits();
        }
        // n HOLES, not n undefineds. The difference is observable: `new
        // Array(3).forEach(f)` calls `f` zero times, and console.log prints
        // `[ <3 empty items> ]`. Growing an empty array leaves exactly that
        // (array.h at setLength), which is why this is a length write and not
        // a fill.
        if (!arrayLengthFits(static_cast<uint32_t>(len))) {
            return Value::fromUndefined().rawBits();
        }
        ArrayHeader::setLength(rtHeap(), out, static_cast<uint32_t>(len));
        return out.get().rawBits();
    }
    for (uint32_t i = 0; i < args.count(); ++i) {
        Rooted<Value> elem{args[i]};
        appendTo(out, elem);
    }
    return out.get().rawBits();
}

uint64_t arrayOf(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> ctor{Value(thisBits)};
    const bool constructed = buildsThroughThis(ctor.get());
    const uint32_t len = args.count();
    const uint64_t given = len;
    Rooted<Value> out{constructed ? constructThrough(ctor, &given) : newEmptyArray()};
    for (uint32_t i = 0; i < len; ++i) {
        Rooted<Value> elem{args[i]};
        emitAt(out, i, elem, constructed);
    }
    setResultLength(out, len, constructed);
    return out.get().rawBits();
}

uint64_t arrayFrom(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> src{args[0]};
    Rooted<Value> mapFn{args[1]};
    Rooted<Value> thisArg{args[2]};
    if (src.get().isNull() || src.get().isUndefined()) {
        return rtThrowTypeError("Array.from requires an array-like or iterable object, not " +
                                rtIterableKindName(src.get()))
            .rawBits();
    }
    // Step 2.a: checked BEFORE anything is iterated, so a bad mapper does not
    // half-consume the source first.
    if (!mapFn.get().isUndefined() && !isCallable(mapFn.get())) {
        return rtThrowTypeError("Array.from: the second argument is not a function").rawBits();
    }
    Rooted<Value> ctor{Value(thisBits)};
    const bool constructed = buildsThroughThis(ctor.get());

    if (!constructed && mapFn.get().isUndefined() && src.get().isString() &&
        rtStringIteratorPristine()) {
        const uint32_t srcLen = src.get().asString<StringHeader>()->getLength();
        StringHeader* const* latin1Chars = StringHeader::latin1CharTableInArena(rtArena());
        if (src.get().asString<StringHeader>()->isLatin1()) {
            if (!arrayLengthFits(srcLen)) return Value::fromUndefined().rawBits();
            ArrayHeader* arr = ArrayHeader::create(rtHeap(), srcLen);
            arr->length = srcLen;
            if (srcLen > 0) {
                const auto* bytes = reinterpret_cast<const uint8_t*>(
                    src.get().asString<StringHeader>()->latin1Data());
                auto* dst = reinterpret_cast<Value*>(arr->elementsData());
                for (uint32_t i = 0; i < srcLen; ++i) {
                    dst[i] = Value::fromString(latin1Chars[bytes[i]]);
                }
            }
            return Value::fromObject(arr).rawBits();
        }
        const uint16_t* u0 = src.get().asString<StringHeader>()->utf16Data();
        uint32_t cpCount = 0;
        for (uint32_t i = 0; i < srcLen; ++i) {
            ++cpCount;
            if (u0[i] >= 0xD800 && u0[i] <= 0xDBFF && i + 1 < srcLen &&
                u0[i + 1] >= 0xDC00 && u0[i + 1] <= 0xDFFF) {
                ++i;
            }
        }
        if (!arrayLengthFits(cpCount)) return Value::fromUndefined().rawBits();
        Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), cpCount))};
        out.get().asObject<ArrayHeader>()->length = cpCount;
        uint32_t writeAt = 0;
        for (uint32_t i = 0; i < srcLen; ++i) {
            const uint16_t* u = src.get().asString<StringHeader>()->utf16Data();
            const uint16_t first = u[i];
            Value piece;
            if (first <= 0xFF) {
                piece = Value::fromString(latin1Chars[first]);
            } else if (first >= 0xD800 && first <= 0xDBFF && i + 1 < srcLen &&
                       u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
                const uint16_t pair[2] = {first, u[i + 1]};
                ++i;
                piece = Value::fromString(StringHeader::createUTF16(rtHeap(), pair, 2));
            } else {
                piece = Value::fromString(StringHeader::createUTF16(rtHeap(), &first, 1));
            }
            out.get().asObject<ArrayHeader>()->elementsData()[writeAt++] = piece;
        }
        return out.get().rawBits();
    }

    // Step 4: `GetMethod(items, @@iterator)` — evaluated once, and opened
    // through `rtGetIteratorFromMethod` when a callable method was read so
    // an accessor or Proxy `get` trap never runs a second time.
    Rooted<Value> iterMethod{Value::fromUndefined()};
    if (rtHasIteratorMethod(src, &iterMethod)) {
        // Step 5.b constructs with NO argument on this path, because the count
        // is not known until the iterator is exhausted — which is the one place
        // the two halves of this member differ in what they hand the base.
        Rooted<Value> out{constructed ? constructThrough(ctor, nullptr) : newEmptyArray()};
        Rooted<Value> rec{iterMethod.get().isUndefined()
                              ? rtOpenIterator(src.get())
                              : rtGetIteratorFromMethod(src, iterMethod)};
        uint32_t i = 0;
        const ElementCallback mapper(mapFn, thisArg, 2);
        // The mapper is user code, and so is the define on a constructed
        // result: step 6.e.viii closes the iterator when either throws.
        rtCloseIteratorOnThrow(rec, [&] {
            while (bronze_iter_step(rec.get().rawBits())) {
                Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
                if (!mapFn.get().isUndefined()) {
                    item.set(mapper(item.get(), Value::fromDouble(i)));
                }
                emitAt(out, i, item, constructed);
                ++i;
            }
        });
        setResultLength(out, i, constructed);
        return out.get().rawBits();
    }

    const uint64_t sourceLen = rtLengthOfArrayLike(src);
    if (!constructed && !rtCheckNewArrayLength(sourceLen)) return Value::fromUndefined().rawBits();
    Rooted<Value> out{constructed ? constructThrough(ctor, &sourceLen) : newEmptyArray()};
    const auto len = static_cast<uint32_t>(std::min<uint64_t>(sourceLen, 4294967295u));
    const ElementCallback mapper(mapFn, thisArg, 2);
    for (uint32_t i = 0; i < len; ++i) {
        Rooted<Value> item{rtArrayLikeElement(src, i)};
        if (!mapFn.get().isUndefined()) {
            item.set(mapper(item.get(), Value::fromDouble(i)));
        }
        emitAt(out, i, item, constructed);
    }
    setResultLength(out, len, constructed);
    return out.get().rawBits();
}

// ---- String (22.1) ----------------------------------------------------------

// 22.1.1.1 as a CONVERSION, which is the whole of this body. A native
// constructor cannot see NewTarget through the uniform calling convention, so
// the `new` form is not a branch here at all: `bronze_construct` recognises
// this function object and builds the String exotic object instead of ever
// entering it (builtin_wrappers.cpp).
uint64_t stringConstructor(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    // Step 1: no argument at all is the empty string, which is NOT the same as
    // `String(undefined)` — that one is the text "undefined".
    if (args.count() == 0) return rtMakeString("").rawBits();
    // 22.1.1.1 step 2: called WITHOUT `new`, a symbol argument is the one value
    // `String` does not put through ToString — it answers
    // SymbolDescriptiveString instead. Reading it as a plain conversion would
    // make `String(sym)` throw, which is a wrong answer rather than a missing
    // feature: the specification says this call is how you spell it.
    if (args[0].isSymbol()) return rtMakeString(rtSymbolDescriptiveString(args[0])).rawBits();
    // 7.1.17 ToString, step 1 included: an object is ToPrimitive'd with hint
    // STRING, so `toString` is tried before `valueOf` — the opposite of what
    // `'' + o` does, and observably so for an object that defines both.
    Rooted<Value> value{args[0]};
    return rtToStringValue(value).rawBits();
}

static inline uint16_t fastToUint16(double n) {
    if (n >= 0.0 && n < 65536.0) return static_cast<uint16_t>(n);
    if (n > -2147483648.0 && n < 2147483648.0) {
        return static_cast<uint16_t>(static_cast<int32_t>(n));
    }
    if (std::isnan(n) || std::isinf(n)) return 0;
    const double wrapped = std::fmod(std::trunc(n), 65536.0);
    return static_cast<uint16_t>(
        static_cast<int32_t>(wrapped < 0 ? wrapped + 65536.0 : wrapped));
}

// 22.1.2.1. Each argument is ToUint16, so `String.fromCharCode(65, 66)` is
// "AB" and a value outside the range wraps rather than being clamped or
// rejected — the truncation ECMA-262 7.1.7 specifies.
uint64_t stringFromCharCode(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc == 0) return Value::fromString(StringHeader::emptyInArena(rtArena())).rawBits();
    if (argc == 1 && Value(argv[0]).isNumber()) {
        const double n = Value(argv[0]).asNumber();
        if (n >= 0.0 && n < 256.0) {
            return Value::fromString(
                       StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(n)))
                .rawBits();
        }
        const uint16_t code = fastToUint16(n);
        if (code <= 0xFF) {
            return Value::fromString(
                       StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(code)))
                .rawBits();
        }
        return Value::fromString(StringHeader::createUTF16(rtHeap(), &code, 1)).rawBits();
    }
    if (argc >= 2 && argc <= 64) {
        uint16_t units[64];
        bool allNumbers = true;
        bool allLatin1 = true;
        for (uint32_t i = 0; i < argc; ++i) {
            const Value v(argv[i]);
            if (!v.isNumber()) {
                allNumbers = false;
                break;
            }
            const uint16_t u = fastToUint16(v.asNumber());
            units[i] = u;
            if (u > 0xFF) allLatin1 = false;
        }
        if (allNumbers) {
            if (allLatin1) {
                if (HeapObjectHeader* h = rtHeap().tryAllocateLeafUninitialized(
                        2 * sizeof(uint32_t) + static_cast<size_t>(argc) + 1, Tag::String)) {
                    auto* out = reinterpret_cast<StringHeader*>(h);
                    out->header.flags = 0;
                    out->length = argc;
                    out->flags = 0;
                    char* text = out->latin1Data();
                    for (uint32_t i = 0; i < argc; ++i) text[i] = static_cast<char>(units[i]);
                    text[argc] = '\0';
                    return Value::fromString(out).rawBits();
                }
            }
            return rtStringFromUnits(units, argc).rawBits();
        }
    }
    RootedArgs args(argc, argv);
    std::vector<uint16_t> units;
    units.reserve(args.count());
    for (uint32_t i = 0; i < args.count(); ++i) {
        // ToUint16 (7.1.7): NaN and the infinities are 0, everything else
        // truncates towards zero and takes the low sixteen bits.
        units.push_back(fastToUint16(rtToNumber(args[i])));
    }
    return rtStringFromUnits(units).rawBits();
}

// 22.1.2.2. CodePointsToString (11.1.6) over the arguments: this is the member
// that can spell an astral character, because 11.1.3 UTF16EncodeCodePoint emits
// a surrogate PAIR at or above 0x10000 where `fromCharCode` above truncates to
// one code unit and loses it.
//
// The three refusals are one step (2.b): a value that is not an integral
// Number, a negative one, or one above 0x10FFFF is a RangeError naming the
// value — catchable, unlike the wrapping `fromCharCode` performs, because a
// code point out of range names a bug in the caller where a code UNIT out of
// range is the defined truncation.
uint64_t stringFromCodePoint(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc == 0) return Value::fromString(StringHeader::emptyInArena(rtArena())).rawBits();
    if (argc == 1 && Value(argv[0]).isNumber()) {
        const double n = Value(argv[0]).asNumber();
        if (std::isfinite(n) && std::trunc(n) == n && n >= 0.0 && n <= 0xFF) {
            return Value::fromString(
                       StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(n)))
                .rawBits();
        }
    }
    RootedArgs args(argc, argv);
    std::vector<uint16_t> units;
    units.reserve(args.count());
    for (uint32_t i = 0; i < args.count(); ++i) {
        // ToNumber is user code (a `valueOf`), so nothing raw is held across
        // it; `units` is a C++ vector of plain integers and holds no heap.
        const double n = rtToNumber(args[i]);
        if (!std::isfinite(n) || std::trunc(n) != n || n < 0.0 || n > 0x10FFFF) {
            char buf[32];
            const size_t len = formatJsNumber(n, buf);
            return rtThrowRangeError("Invalid code point " + std::string(buf, len)).rawBits();
        }
        const uint32_t cp = static_cast<uint32_t>(n);
        if (cp <= 0xFFFF) {
            units.push_back(static_cast<uint16_t>(cp));
            continue;
        }
        const uint32_t rest = cp - 0x10000;
        units.push_back(static_cast<uint16_t>(0xD800 + (rest >> 10)));
        units.push_back(static_cast<uint16_t>(0xDC00 + (rest & 0x3FF)));
    }
    return rtStringFromUnits(units).rawBits();
}

// 22.1.2.4 String.raw(template, ...substitutions). The one member of `String`
// that is not about characters at all: it reads the `raw` array a TAGGED
// TEMPLATE hands its tag and joins it with the substitutions, so
// `String.raw`\n`` is a two-character string rather than a newline.
//
// The template is an ORDINARY argument here, not a syntactic form: step 2 is
// ToObject and step 3 is Get(cooked, "raw"), so `String.raw({raw: ['a','b']},
// 1)` is "a1b" and is pinned as such. Both reads go through the general
// array-like protocol (7.3.18 LengthOfArrayLike, then Get per index), which is
// why a plain object with a `length` works exactly as an array does.
uint64_t stringRaw(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    (void)thisBits;
    RootedArgs args(argc, argv);
    Rooted<Value> cooked{args[0]};
    if (cooked.get().isUndefined() || cooked.get().isNull()) {
        return rtThrowTypeError("String.raw called on " + rtIterableKindName(cooked.get()))
            .rawBits();
    }
    // `raw` is read with the generic element path rather than an interned key,
    // because the receiver can be any object a program built — including one
    // whose `raw` is an accessor. The key is hoisted into its own statement:
    // making it a sibling argument of the receiver read would leave the
    // evaluation order to the compiler, and one of the two allocates.
    Rooted<Value> rawKey{rtMakeString("raw")};
    Rooted<Value> literals{
        Value(bronze_elem_get(cooked.get().rawBits(), rawKey.get().rawBits()))};
    // Step 3 is ToObject(raw): only undefined/null throw. A primitive string
    // wraps to a String object whose `length` is its code-unit count and whose
    // indices are its characters — both of which the generic element path
    // already answers for a bare string, so no wrapper is materialized. Every
    // other primitive wraps to an object with no `length`, and
    // ToLength(undefined) is 0: the empty string, not an error.
    if (literals.get().isUndefined() || literals.get().isNull()) {
        return rtThrowTypeError("String.raw: the template's `raw` is " +
                                rtIterableKindName(literals.get()))
            .rawBits();
    }
    const uint32_t literalCount = literals.get().isString()
                                      ? literals.get().asString<StringHeader>()->length
                                      : rtArrayLikeLength(literals);
    // Step 5: an empty `raw` is the empty string, before any substitution is
    // even converted.
    Rooted<Value> out{rtMakeString("")};
    for (uint32_t i = 0; i < literalCount; ++i) {
        Rooted<Value> segment{rtArrayLikeElement(literals, i)};
        segment.set(rtValueToString(segment.get()));
        out.set(Value(bronze_string_concat(out.get().rawBits(), segment.get().rawBits())));
        // Step 8.d: the LAST literal ends the string — a substitution after it
        // is never read, and `String.raw({raw:['a']}, 1)` is "a".
        if (i + 1 == literalCount) break;
        if (i + 1 >= args.count()) continue;
        Rooted<Value> sub{rtValueToString(args[i + 1])};
        out.set(Value(bronze_string_concat(out.get().rawBits(), sub.get().rawBits())));
    }
    return out.get().rawBits();
}

// ---- Boolean (20.3) ---------------------------------------------------------

// 20.3.1.1 as a conversion, for the same reason `String` is one: the `new` form
// is intercepted before this body runs. `Boolean(x)` is exactly ToBoolean, which
// is the only use a program that is not testing wrapper identity ever has for
// it.
uint64_t booleanConstructor(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    return Value::fromBool(bronze_truthy(args[0].rawBits())).rawBits();
}

// ---- the registry -----------------------------------------------------------

using StaticFn = NativeMethod;

// Arity 0 everywhere a builtin is variadic, for the reason a builtin is an
// ordinary function object: `FunctionHeader::arity` is the count a short call
// is PADDED to, so a variadic native declaring 2 would see `Array.of(1)` as
// `(1, undefined)` and produce a two-element array. The `length` column beside
// it is the clause's number, which is why the two differ on every variadic.
const StaticFn kArrayStatics[] = {
    {"from", arrayFrom, 0, 1},
    {"fromAsync", rtArrayFromAsyncBuiltin, 0, 1},
    {"isArray", bronze_array_is_array, 1, 1},
    {"of", arrayOf, 0, 0},
};

const StaticFn kStringStatics[] = {
    {"fromCharCode", stringFromCharCode, 0, 1},
    {"fromCodePoint", stringFromCodePoint, 0, 1},
    // Arity 0, not 1: `raw` is variadic and a short call padded to one argument
    // would hand it an `undefined` substitution that step 8.e would then
    // stringify into the result.
    {"raw", stringRaw, 0, 1},
};

// Real static members of each constructor that bronze has not built.
// `Array.prototype` left this list when it became an object of its own
// (builtin_array.cpp): an array still answers its members BESIDE the value,
// but the VALUE the expression denotes is real now — the same method objects,
// off the same table, with a write to it refused by name so nothing can be
// installed there that no array would find. `String.prototype`,
// `Boolean.prototype` and `Number.prototype` are answered from the
// constructor's own prototype slot.
//
// Neither has an unimplemented static left: 23.1.2 names four members and
// 22.1.2 three, and bronze answers all of them. Spelled as empty lists rather
// than deleted from the table below, because the NEXT member ECMA-262 adds
// has to land here, and a null pointer that has to be re-derived is how it
// lands as `undefined` instead.
const char* const* const kArrayCtorUnimplemented = nullptr;
constexpr size_t kArrayCtorUnimplementedCount = 0;
const char* const* const kStringCtorUnimplemented = nullptr;
constexpr size_t kStringCtorUnimplementedCount = 0;

struct CtorEntry {
    const char* name;
    bronze_fn_code code;
    // 10.2.10's `length` for the constructor itself; the padding arity is 0 for
    // every one of them, for the reason `ctorObject` gives.
    uint32_t length;
    const StaticFn* statics;
    size_t staticCount;
    const char* const* unimplemented;
    size_t unimplementedCount;
    // The intrinsic prototype this constructor's instances have, or null when
    // its instances have no prototype OBJECT at all — which is what separates
    // the two kinds of constructor in this file. `Array` builds a value whose
    // members are answered beside it, so `new` can simply run the body: 23.1.1.1
    // reads NewTarget only to pick a prototype, which is why `Array(x)` and
    // `new Array(x)` agree. `String` and `Boolean` build a WRAPPER, which the
    // body cannot return at all (13.3.5.1 discards a primitive return in favour
    // of the plain instance), so `bronze_construct` builds it from this rather
    // than entering the body.
    Value (*prototype)();
    // Own properties this constructor carries that are not in the table above,
    // installed on the function object the first time anything asks for it.
    // `Number` is the one entry that has any: its fourteen statics are the
    // tables in builtin_number.cpp, and 21.1.2 makes them non-enumerable own
    // properties rather than the beside-the-value answers `Array.from` and
    // `String.fromCharCode` are — so a program can ask `'EPSILON' in Number`
    // and get the language's answer. Idempotent, because every route to a
    // constructor reaches the same interned function object.
    void (*decorate)(Rooted<Value>&);
};

// 28.2.1.2 Proxy.revocable. Revocation flips every internal method to a
// TypeError, which is a per-operation check the proxy kind does not carry —
// so the whole member is refused here, by name, rather than handed out as a
// pair whose `revoke` would quietly do nothing.
const StaticFn kProxyStatics[] = {
    {"revocable", rtProxyRevocable, 2, 2},
};

const CtorEntry kCtors[] = {
    {"Array", arrayConstructor, 1, kArrayStatics, std::size(kArrayStatics),
     kArrayCtorUnimplemented, kArrayCtorUnimplementedCount, nullptr, nullptr},
    {"String", stringConstructor, 1, kStringStatics, std::size(kStringStatics),
     kStringCtorUnimplemented, kStringCtorUnimplementedCount, rtStringPrototype, nullptr},
    {"Boolean", booleanConstructor, 1, nullptr, 0, nullptr, 0, rtBooleanPrototype, nullptr},
    // No unimplemented list: 21.1.2 names fifteen own properties and bronze
    // answers all fifteen (builtin_number.cpp says so at the table).
    {"Number", rtNumberConstructorBody, 1, nullptr, 0, nullptr, 0, rtNumberPrototype,
     rtInstallNumberStatics},
    {"Proxy", rtProxyConstructor, 2, kProxyStatics, std::size(kProxyStatics), nullptr, 0, nullptr,
     nullptr},
};

// Arity 0 for the constructors too, and here it decides an answer rather than
// an optimisation: `new Array(3)` padded to any fixed arity would arrive as
// `(3, undefined)`, take 23.1.1.1's element-list branch and produce `[3,
// undefined]` where the language says three holes.
//
// The `prototype` slot is filled in on first demand rather than left to
// `rtEnsureFunctionPrototype`, which mints a FRESH empty object for a function
// that has none — and that object is what `String.prototype` would read and
// what `instanceof` would compare against, so a wrapper would not be an
// `instanceof String`. Filling it here makes those one answer.
Value ctorObject(const CtorEntry& entry) {
    Rooted<Value> fn{rtNativeFunction(entry.code, 0, entry.name, entry.length)};
    if (entry.prototype && !fn.get().asObject<FunctionHeader>()->prototype.isObject()) {
        Rooted<Value> proto{entry.prototype()};
        FunctionHeader* live = fn.get().asObject<FunctionHeader>();
        live->prototype = proto.get();
        // Memoized on the prototype's identity, so repeating this read cannot
        // leak a shape per call. Nothing ever builds an object from it —
        // `bronze_construct` does not reach the ordinary instance path for
        // these two.
        live->instance_shape = rtRootShapeForPrototype(proto.get());
    }
    // The array constructor keeps its table slot NULL for the reason
    // `rtGlobalConstructorMember` names — an entry with one joins
    // `rtPrimitiveWrapperConstructorName`'s list — but its FunctionHeader slot
    // still has to hold %Array.prototype%, because generated code reads
    // `f.prototype` inline out of that slot (il_ic_lowering.cpp) and never
    // reaches the property path that knows better. Leaving it empty let the
    // first `new Array(...)` — or the species creation inside `[].map(...)` —
    // mint a FRESH object through `rtEnsureFunctionPrototype`, after which
    // `Array.prototype` was an empty object for the rest of the program and a
    // method installed on it was found by nothing.
    if (entry.code == arrayConstructor &&
        !fn.get().asObject<FunctionHeader>()->prototype.isObject()) {
        Rooted<Value> proto{rtArrayPrototypeObject()};
        FunctionHeader* live = fn.get().asObject<FunctionHeader>();
        live->prototype = proto.get();
        live->instance_shape = rtRootShapeForPrototype(proto.get());
        // 23.1.2.5 `get [Symbol.species]`.
        rtDefineSpeciesGetter(fn);
    }
    if (entry.decorate) entry.decorate(fn);
    return fn.get();
}

}  // namespace

// ---- the array-like protocol (7.3.18, 7.3.19, 23.1.2.1 step 3) --------------
//
// These three live here because `Array.from` is the member that has to tell the
// two protocols apart, and they are exported because it is not the only one:
// `Function.prototype.apply` and `Reflect.apply` build their argument list from
// CreateListFromArrayLike (7.3.19), and the nine typed-array constructors fall
// back to the array-like path when the source has no @@iterator (23.2.5.1 step
// 5.c). One answer to "is this iterable, and how long is it?" rather than four,
// because four is how they would come to disagree about `{length: 2}`.

// Does 23.1.2.1 step 3's GetMethod(items, @@iterator) find something? The
// shapeless fast kinds answer yes without a property read at all —
// `rtOpenIterator` steps an array, a string and a typed array from a cursor —
// and anything else is asked for the well-known key (a Map and a Set carry
// theirs on their prototype like any ordinary object), because the answer
// decides between the iterator path and the array-like one and getting it
// wrong turns `Array.from(userIterable)` into an empty array.
bool rtHasIteratorMethod(Rooted<Value>& src, Rooted<Value>* methodOut) {
    if (src.get().isString() && rtStringIteratorPristine()) return true;
    if (!src.get().isObject() && !src.get().isString()) return false;
    if (src.get().isObject()) {
        const uint16_t flags = src.get().asObject<HeapObjectHeader>()->flags;
        if (flags == HeapKind::Array &&
            src.get().asObject<ArrayHeader>()->isBare()) {
            return true;
        }
        if (flags == TypedArrayHeader::kFlags &&
            rtTypedArrayIteratorPristine(src.get().asObject<TypedArrayHeader>())) {
            return true;
        }
    }
    Rooted<Value> key{rtIteratorKey()};
    Rooted<Value> method{Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits()))};
    if (method.get().isUndefined() || method.get().isNull()) return false;
    if (!isCallable(method.get())) {
        rtThrowTypeError("Symbol.iterator is not a function");
        return false;
    }
    if (methodOut) methodOut->set(method.get());
    return true;
}

// 7.3.18 LengthOfArrayLike: ToLength of the `length` property. A missing
// `length` is ToLength(undefined), which is 0 — an empty result rather than an
// error, which is what the specification says and what
// `new Float64Array({valueOf(){return 4}})` therefore produces: a length-0
// view, because an object with a `valueOf` and no `length` is an array-like of
// no elements and not a number in disguise.
//
// Array and typed array read their own header because the answer is right
// there. EVERY OTHER object goes through the generic Get, which is what the
// step says and, unlike a direct `getProp`, is what reaches a `length` that
// lives behind a getter, up a prototype chain, or on a PROXY. The last of
// those is not hypothetical: a host object — an embedder's array-like, an
// interpreted array crossing a bridge — is not flagged plain, and the shape
// this replaces answered 0 for it silently. `f.apply(null, list)` then called
// with no arguments at all: not an error anywhere, just every parameter
// undefined, several frames from the `apply`.
//
// The read can run a getter, so the object arrives through a root.
uint64_t rtLengthOfArrayLike(Rooted<Value>& src) {
    if (!src.get().isObject()) return 0;
    const uint16_t flags = src.get().asObject<HeapObjectHeader>()->flags;
    if (flags == HeapKind::Array) return src.get().asObject<ArrayHeader>()->length;
    if (flags == TypedArrayHeader::kFlags) return src.get().asObject<TypedArrayHeader>()->length;
    Rooted<Value> key{rtMakeString("length")};
    const double len =
        rtToNumber(Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits())));
    if (!(len >= 1.0)) return 0;
    return len >= 9007199254740991.0 ? 9007199254740991ull : static_cast<uint64_t>(len);
}

// 10.4.2.2 ArrayCreate step 1.
bool rtCheckNewArrayLength(uint64_t length) {
    if (length <= 4294967295u) return true;
    rtThrowRangeError("Invalid array length");
    return false;
}

// The same for a caller that builds a list of the elements, which no more than
// 2^32 - 1 of could be held.
uint32_t rtArrayLikeLength(Rooted<Value>& src) {
    return static_cast<uint32_t>(std::min<uint64_t>(rtLengthOfArrayLike(src), 4294967295u));
}

// 7.3.19 has no length cap and neither does the language; what has one is the
// machine. An argument list is a contiguous block of ROOTED slots, so
// `f.apply(null, {length: 4294967295})` would ask for 32 GB of them before a
// single one could be filled -- and `std::bad_alloc` unwinding out of a helper
// generated code called is the one failure mode this runtime must not have
// (see `arrayLengthFits` above, which refuses for the same reason).
//
// So the block is bounded, and the bound is named in the refusal rather than
// left as a crash. It is far above any real call: an argument list is written
// by a program, not generated, and 65535 is the count past which every engine
// in use also refuses.
bool rtCheckAppliedArgumentCount(uint32_t count, const char* member) {
    if (count <= kMaxAppliedArguments) return true;
    rtThrowRangeError(std::string(member) + ": an argument list of " + std::to_string(count) +
                      " does not fit in a call frame (the limit is " +
                      std::to_string(kMaxAppliedArguments) + ")");
    return false;
}

// One element of an array-like, by index. This is Get(obj, ToString(index)),
// which is what makes a HOLE and a missing index both read as `undefined` —
// 7.3.19 has no notion of a hole and neither does the argument list it builds.
Value rtArrayLikeElement(Rooted<Value>& src, uint32_t index) {
    if (rtHoldsNoIndex(src.get())) return Value::fromUndefined();
    return Value(bronze_elem_get(src.get().rawBits(), Value::fromDouble(index).rawBits()));
}

Value rtGlobalConstructor(const std::string& name) {
    for (const CtorEntry& entry : kCtors) {
        if (name == entry.name) return ctorObject(entry);
    }
    return Value::fromUndefined();
}

Value rtArrayConstructorObject() { return ctorObject(kCtors[0]); }

Value rtStringConstructorObject() { return ctorObject(kCtors[1]); }

Value rtBooleanConstructorObject() { return ctorObject(kCtors[2]); }

Value rtNumberConstructorObject() { return ctorObject(kCtors[3]); }

const char* rtPrimitiveWrapperConstructorName(Value fn) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return nullptr;
    }
    const bronze_fn_code code = fn.asObject<FunctionHeader>()->code;
    for (const CtorEntry& entry : kCtors) {
        if (entry.code == code && entry.prototype) return entry.name;
    }
    return nullptr;
}

const char* rtIntrinsicConstructorName(Value fn) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return nullptr;
    }
    const bronze_fn_code code = fn.asObject<FunctionHeader>()->code;
    for (const CtorEntry& entry : kCtors) {
        if (entry.code == code) return entry.name;
    }
    return nullptr;
}

bool rtIntrinsicConstructorHasTableStatics(Value fn) noexcept {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return false;
    }
    const bronze_fn_code code = fn.asObject<FunctionHeader>()->code;
    for (const CtorEntry& entry : kCtors) {
        if (entry.code == code) {
            return entry.staticCount > 0 || entry.unimplementedCount > 0;
        }
    }
    return false;
}

bool rtIsArrayConstructor(Value fn) {
    return fn.isObject() && fn.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
           fn.asObject<FunctionHeader>()->code == kCtors[0].code;
}

bool rtGlobalConstructorMember(Value fn, const std::string& key, Value& out) {
    if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return false;
    }
    const bronze_fn_code code = fn.asObject<FunctionHeader>()->code;
    for (const CtorEntry& entry : kCtors) {
        if (entry.code != code) continue;
        // 22.1.2.3 / 20.3.2.1, ahead of the statics and of the function's own
        // prototype slot further down the property path. The slot holds the
        // same object, so this is about where the answer is WRITTEN rather than
        // what it is: one line here keeps `Array.prototype`'s named refusal
        // legible beside the two that now answer.
        if (entry.prototype && key == "prototype") {
            out = entry.prototype();
            return true;
        }
        // 23.1.3.4's holder, answered HERE and not through the entry's
        // prototype slot: filling that slot would put `Array` on
        // `rtPrimitiveWrapperConstructorName`'s list — it reports any entry
        // with a prototype — and `new Array` would build a wrapper instead of
        // running 23.1.1.1.
        if (key == "prototype" && entry.code == arrayConstructor) {
            out = rtArrayPrototypeObject();
            return true;
        }
        // Once the program has written to this constructor's statics, its own
        // slots hold them (rtInstallGlobalConstructorStatics) and are the answer:
        // the table would hand back `Array.isArray` after `Array.isArray = f`
        // or after `delete Array.isArray`. (A name the program defined there
        // is answered ahead of this whole function by rtFunctionMember, so
        // a polyfill for a member bronze has not built is not diagnosed.)
        if (!fn.asObject<FunctionHeader>()->isStaticsMaterialized()) {
            for (size_t i = 0; i < entry.staticCount; ++i) {
                if (const StaticFn& s = entry.statics[i]; key == s.name) {
                    out = rtNativeFunction(s.code, s.arity, s.name, s.length);
                    return true;
                }
            }
        }
        // Diagnoses and does not return for a name on the list, which is what
        // keeps `Array.prototype` from being answered by the FunctionHeader's
        // own prototype slot further down the property path. Anything else
        // falls through to the ordinary function-member treatment, so
        // `Array.call` stays the named error `Function.prototype` gives it.
        rtCheckUnimplementedMember(entry.name, entry.unimplemented, entry.unimplementedCount,
                                   key);
        return false;
    }
    return false;
}

bool rtGlobalConstructorStaticMatches(bronze_fn_code ctorCode, const std::string& key,
                                      bronze_fn_code calleeCode) noexcept {
    // The exotic method-IC latch's witness (rt_method_call.cpp): does
    // (ctorCode, key) name a static in the table above whose body IS
    // calleeCode? A pure walk over the same C arrays the read path answers
    // from — comparing code pointers rather than function objects, because the
    // latch runs where an allocation would invalidate its caller's raw
    // pointers and interning an object is exactly an allocation.
    if (!ctorCode || !calleeCode) return false;
    for (const CtorEntry& entry : kCtors) {
        if (entry.code != ctorCode) continue;
        for (size_t i = 0; i < entry.staticCount; ++i) {
            if (key == entry.statics[i].name) return entry.statics[i].code == calleeCode;
        }
        return false;
    }
    return false;
}

bool rtFunctionShapeHolds(Value fn, Value key) {
    const Shape* shape = fn.asObject<FunctionHeader>()->shape;
    PropertyInfo own;
    return shape != nullptr && shape->lookupProperty(PropertyKey::fromValue(key), own);
}

bool rtShadowsReadOnly(Value holder, Value key) {
    if (!rtIsHardened(holder)) return false;
    // Read-only by the standard, before lockdown froze the rest.
    if (const Dictionary* d = rtIntegrityTable(holder)) {
        const DictEntry* e = key.isString() || key.isSymbol() ? d->find(PropertyKey::fromValue(key)) : nullptr;
        if (e != nullptr && !e->frozen) return false;
    }
    return holder.asObject<HeapObjectHeader>()->flags != HeapKind::Function || !key.isString() ||
           !holder.asObject<FunctionHeader>()->ownsHeaderKey(rtUtf8Chars(key.asString<StringHeader>()));
}

void rtPrepareFunctionOwnWrite(Rooted<Value>& fn) {
    if (rtInstallGlobalConstructorStatics(fn) ||
        fn.get().rawBits() == rtFunctionPrototypeObject().rawBits()) {
        bumpProtoMutationEpoch();
    }
    rtEnsureFunctionProperties(fn);
}

bool rtInstallGlobalConstructorStatics(Rooted<Value>& ctor) {
    if (!ctor.get().isObject() ||
        ctor.get().asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return false;
    }
    const bronze_fn_code code = ctor.get().asObject<FunctionHeader>()->code;
    for (const CtorEntry& entry : kCtors) {
        if (entry.code != code || entry.staticCount == 0) continue;
        // Once only: after the first time its own slots are the statics' home and
        // what the program wrote there since (an assignment, a delete) must
        // not be put back.
        if (ctor.get().asObject<FunctionHeader>()->isStaticsMaterialized()) return true;
        rtEnsureFunctionProperties(ctor);
        for (size_t i = 0; i < entry.staticCount; ++i) {
            // The SAME interned function object the read path hands out, so
            // `Array.of === MyArr.of` however either was reached.
            const StaticFn& s = entry.statics[i];
            Rooted<Value> key{rtMakeString(s.name)};
            Rooted<Value> fn{rtNativeFunction(s.code, s.arity, s.name, s.length)};
            ctor.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn,
                                                        /*ic=*/nullptr, /*enumerable=*/false,
                                                        /*defineOwn=*/true);
        }
        // `prototype` is deliberately NOT among them: it is the base's own
        // object and a subclass has one of its own, so copying it here would
        // put %Array.prototype% on a chain `MyArr.prototype` already sits at
        // the bottom of.
        ctor.get().asObject<FunctionHeader>()->setStaticsMaterialized();
        return true;
    }
    return false;
}

// 23.1.2.2. The question is about the KIND of the object, not about anything a
// program can install, which is why it is a flags test and not a property read.
extern "C" uint64_t bronze_array_is_array(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc == 0) return Value::fromBool(false).rawBits();
    const Value arg(argv[0]);
    if (!arg.isObject()) return Value::fromBool(false).rawBits();
    const uint16_t flags = arg.asObject<HeapObjectHeader>()->flags;
    if (flags == HeapKind::Array) return Value::fromBool(true).rawBits();
    if (flags != HeapKind::Proxy && arg.rawBits() != rtArrayPrototypeObjectIfBuilt().rawBits()) {
        return Value::fromBool(false).rawBits();
    }
    RootedArgs args(argc, argv);
    // 7.2.2 IsArray, which sees through a proxy to its target and throws for a
    // revoked one — and which answers by identity for `Array.prototype`, an
    // Array exotic object (23.1.3) that bronze keeps as a plain one.
    const bool isArray = rtIsArray(args[0]);
    return Value::fromBool(isArray).rawBits();
}

extern "C" bool bronze_rt_is_array(uint64_t bits) {
    return rtIsArray(Value(bits));
}

const char* rtArrayNativeName(const void* code) {
    if (code == reinterpret_cast<const void*>(bronze_array_is_array)) return "Array.isArray";
    return nullptr;
}

}  // namespace bronze::runtime
