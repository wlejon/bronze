// `JSON.stringify` — ECMA-262 25.5.2.
//
// The format is NOT console.log's, which is an inspect format with deliberate
// divergences from node, because its output is for a human reading a terminal;
// this output is data another program parses, so it has no divergences
// available to it. The two therefore share no code, and the differences are the
// point rather than an oversight: quoted keys, no space unless `space` asked
// for one, `"a"` where inspect writes `'a'`, `null` for NaN and both
// infinities, and `undefined` omitted from an object but written as `null` in
// an array.
//
// The order of an object's members is own-enumerable order, which already fixes
// and `bronze_object_keys` already answers — this file never sorts and never
// re-derives it.

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/namespace.h"
#include "runtime/number_format.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

using Units = std::vector<uint16_t>;

// 7.2.3 IsCallable over the whole value model — a Proxy over a function is
// callable too, as a toJSON, as a replacer, and as the value step 3 omits.
bool isCallable(Value v) { return rtIsCallableValue(v); }

bool isArray(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Array;
}

bool isNumberLike(Value v) { return v.isNumber() || v.isInt32(); }

double numberOf(Value v) {
    return v.isInt32() ? static_cast<double>(static_cast<int32_t>(v.payload())) : v.asNumber();
}

void appendAscii(Units& out, const char* text) {
    for (const char* p = text; *p; ++p) out.push_back(static_cast<uint16_t>(*p));
}

void appendAscii(Units& out, const std::string& text) {
    for (char c : text) out.push_back(static_cast<uint16_t>(static_cast<unsigned char>(c)));
}

// 25.5.2.2 QuoteJSONString, which is defined per CODE UNIT and not per code
// point. A well-formed surrogate PAIR passes through whole, so an emoji comes
// out as itself; an unpaired surrogate is escaped, because the result has to
// be well-formed text that re-parses to the same string. Escaping per code
// point would either drop the unpaired half or replace it with U+FFFD, and
// both of those lose data JSON is obliged to carry.
void quoteJsonString(const Units& units, Units& out) {
    static const char* kHex = "0123456789abcdef";
    out.push_back(u'"');
    for (size_t i = 0; i < units.size(); ++i) {
        const uint16_t c = units[i];
        switch (c) {
            case 0x08: appendAscii(out, "\\b"); continue;
            case 0x09: appendAscii(out, "\\t"); continue;
            case 0x0A: appendAscii(out, "\\n"); continue;
            case 0x0C: appendAscii(out, "\\f"); continue;
            case 0x0D: appendAscii(out, "\\r"); continue;
            case 0x22: appendAscii(out, "\\\""); continue;
            case 0x5C: appendAscii(out, "\\\\"); continue;
            default: break;
        }
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units.size() && units[i + 1] >= 0xDC00 &&
            units[i + 1] <= 0xDFFF) {
            out.push_back(c);
            out.push_back(units[i + 1]);
            ++i;
            continue;
        }
        if (c < 0x20 || (c >= 0xD800 && c <= 0xDFFF)) {
            appendAscii(out, "\\u");
            out.push_back(static_cast<uint16_t>(kHex[(c >> 12) & 0xF]));
            out.push_back(static_cast<uint16_t>(kHex[(c >> 8) & 0xF]));
            out.push_back(static_cast<uint16_t>(kHex[(c >> 4) & 0xF]));
            out.push_back(static_cast<uint16_t>(kHex[c & 0xF]));
            continue;
        }
        out.push_back(c);
    }
    out.push_back(u'"');
}

struct State {
    Units indent;
    Units gap;
    // A POINTER into the caller's rooted slot rather than a Value, because a
    // replacer survives every call it makes and a raw copy here would name
    // where it used to be after the first collection inside one.
    Value* replacer = nullptr;
    bool hasPropertyList = false;
    std::vector<Units> propertyList;
    // Pointers into the rooted slots the recursion holds, for the same reason.
    std::vector<Value*> stack;
};

bool serializeProperty(State& state, const Units& key, Rooted<Value>& holder, Units& out);

bool alreadyOnStack(const State& state, Value v) {
    for (const Value* slot : state.stack) {
        if (slot->rawBits() == v.rawBits()) return true;
    }
    return false;
}

// The two container writers differ only in their brackets and in what an
// `undefined` member does, so the bracket-and-indent half is written once.
void joinPartial(const std::vector<Units>& partial, const Units& indent, const Units& stepback,
                 const Units& gap, char16_t open, char16_t close, Units& out) {
    if (partial.empty()) {
        out.push_back(static_cast<uint16_t>(open));
        out.push_back(static_cast<uint16_t>(close));
        return;
    }
    out.push_back(static_cast<uint16_t>(open));
    if (gap.empty()) {
        for (size_t i = 0; i < partial.size(); ++i) {
            if (i != 0) out.push_back(u',');
            out.insert(out.end(), partial[i].begin(), partial[i].end());
        }
        out.push_back(static_cast<uint16_t>(close));
        return;
    }
    out.push_back(u'\n');
    for (size_t i = 0; i < partial.size(); ++i) {
        if (i != 0) {
            out.push_back(u',');
            out.push_back(u'\n');
        }
        out.insert(out.end(), indent.begin(), indent.end());
        out.insert(out.end(), partial[i].begin(), partial[i].end());
    }
    out.push_back(u'\n');
    out.insert(out.end(), stepback.begin(), stepback.end());
    out.push_back(static_cast<uint16_t>(close));
}

// 25.5.2.5 SerializeJSONArray. `undefined`, a function and a hole all become
// `null` here — an array's shape is its length, so there is nothing to omit.
// 25.5.2.5 SerializeJSONArray. `length` is passed in rather than read here
// because the value is not always an ArrayHeader: a Proxy over an array
// serializes as an array (step 4 of SerializeJSONProperty asks IsArray, which
// sees through proxies) and its length is whatever its `get` trap answers.
bool serializeArray(State& state, Rooted<Value>& value, uint32_t length, Units& out) {
    if (alreadyOnStack(state, value.get())) {
        rtThrowTypeError("Converting circular structure to JSON");
        return false;
    }
    state.stack.push_back(value.slot_ptr());
    const Units stepback = state.indent;
    state.indent.insert(state.indent.end(), state.gap.begin(), state.gap.end());

    std::vector<Units> partial;
    for (uint32_t i = 0; i < length; ++i) {
        Units key;
        appendAscii(key, std::to_string(i));
        Units element;
        if (!serializeProperty(state, key, value, element)) appendAscii(element, "null");
        partial.push_back(std::move(element));
    }
    joinPartial(partial, state.indent, stepback, state.gap, u'[', u']', out);

    state.stack.pop_back();
    state.indent = stepback;
    return true;
}

// 25.5.2.4 SerializeJSONObject. A member whose serialization is `undefined` is
// OMITTED, which is the one place an object and an array differ.
bool serializeObject(State& state, Rooted<Value>& value, Units& out) {
    if (alreadyOnStack(state, value.get())) {
        rtThrowTypeError("Converting circular structure to JSON");
        return false;
    }
    state.stack.push_back(value.slot_ptr());
    const Units stepback = state.indent;
    state.indent.insert(state.indent.end(), state.gap.begin(), state.gap.end());

    std::vector<Units> keys;
    if (state.hasPropertyList) {
        keys = state.propertyList;
    } else {
        Rooted<Value> keyArray{Value(bronze_object_keys(value.get().rawBits()))};
        const uint32_t count = keyArray.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < count; ++i) {
            Value k = keyArray.get().asObject<ArrayHeader>()->getElem(i);
            keys.push_back(rtStringUnits(k.asString<StringHeader>()));
        }
    }

    std::vector<Units> partial;
    for (size_t i = 0; i < keys.size(); ++i) {
        Units serialized;
        if (!serializeProperty(state, keys[i], value, serialized)) {
            continue;  // undefined: the member is not written at all
        }
        Units member;
        quoteJsonString(keys[i], member);
        member.push_back(u':');
        // The space after the colon exists only when the gap does, which is
        // 25.5.2.4 step 8.b.ii read literally and the reason `{"a":1}` and
        // `{\n  "a": 1\n}` differ by more than newlines.
        if (!state.gap.empty()) member.push_back(u' ');
        member.insert(member.end(), serialized.begin(), serialized.end());
        partial.push_back(std::move(member));
    }
    joinPartial(partial, state.indent, stepback, state.gap, u'{', u'}', out);

    state.stack.pop_back();
    state.indent = stepback;
    return true;
}

// A Proxy. 25.5.2.3 step 4 asks IsArray (7.2.2), which walks the proxy's
// target chain — a proxy over an array IS an array to JSON, and a revoked
// one in that chain is a TypeError — and everything after that goes through
// the proxy's own traps: `bronze_object_keys` (ownKeys +
// getOwnPropertyDescriptor) and `bronze_elem_get` (get) already do, so the
// object walk needs no proxy-specific code, and the array walk only needs
// `length` read the same way.
bool serializeProxy(State& state, Rooted<Value>& value, Units& out) {
    Value target = value.get();
    while (target.isObject() && target.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        const ProxyHeader* proxy = target.asObject<ProxyHeader>();
        if (proxy->revoked()) {
            rtThrowTypeError("Cannot perform 'IsArray' on a proxy that has been revoked");
            return false;
        }
        target = proxy->target;
    }
    if (!isArray(target)) return serializeObject(state, value, out);

    Rooted<Value> lengthKey{rtMakeString("length")};
    Rooted<Value> lengthValue{
        Value(bronze_elem_get(value.get().rawBits(), lengthKey.get().rawBits()))};
    // 7.1.20 ToLength, capped where the loop's index is: a trap answering
    // more than that is asking for a string no heap could hold anyway.
    const double n = rtToNumber(lengthValue.get());
    uint32_t length = 0;
    if (n > 0) length = n >= 4294967295.0 ? 4294967295u : static_cast<uint32_t>(n);
    return serializeArray(state, value, length, out);
}

// 25.5.2.3 SerializeJSONProperty. False means "undefined" — the caller decides
// whether that is an omission (an object member) or a `null` (an array
// element), which is the whole difference between the two containers.
bool serializeProperty(State& state, const Units& key, Rooted<Value>& holder, Units& out) {
    rtCheckNativeStack();
    Rooted<Value> keyString{rtStringFromUnits(key)};
    Rooted<Value> value{
        Value(bronze_elem_get(holder.get().rawBits(), keyString.get().rawBits()))};

    // Step 2: `toJSON` is consulted on any object, which is how a class
    // chooses its own wire form. It is read with the ordinary property
    // machinery, so an inherited one is found.
    if (value.get().isObject()) {
        Rooted<Value> name{rtMakeString("toJSON")};
        Rooted<Value> toJson{
            Value(bronze_elem_get(value.get().rawBits(), name.get().rawBits()))};
        if (isCallable(toJson.get())) {
            uint64_t args[1] = {keyString.get().rawBits()};
            value.set(Value(
                bronze_dynamic_call(toJson.get().rawBits(), value.get().rawBits(), 1, args)));
        }
    }

    // Step 3: the replacer FUNCTION sees every key including the root's, whose
    // key is the empty string, and its receiver is the holder.
    if (state.replacer && isCallable(*state.replacer)) {
        uint64_t args[2] = {keyString.get().rawBits(), value.get().rawBits()};
        value.set(Value(bronze_dynamic_call(state.replacer->rawBits(), holder.get().rawBits(), 2,
                                            args)));
    }

    // Step 4: a primitive WRAPPER is unwrapped before the type dispatch below —
    // [[NumberData]] through ToNumber, [[StringData]] through ToString,
    // [[BooleanData]] straight out of the slot. Without it a wrapper fell into
    // the object arm and serialized as `{}`, which is well-formed JSON and the
    // wrong value, so nothing in the output said it had happened. It sits after
    // `toJSON` and the replacer because that is where the clause puts it: an
    // object either of those RETURNED is unwrapped too.
    if (Value prim; rtWrapperPrimitive(value.get(), prim)) value.set(prim);
    // The same step's [[BigIntData]] arm: the box unwraps to the BigInt, which
    // the dispatch below then refuses exactly as it refuses the primitive. A
    // Symbol object is NOT in the list and stays an object — `{}` — which is
    // what 25.5.2.2 step 4 says.
    if (Value big; rtBigIntWrapperData(value.get(), big)) value.set(big);

    const Value v = value.get();
    if (v.isNull()) {
        appendAscii(out, "null");
        return true;
    }
    if (v.isBool()) {
        appendAscii(out, v.asBool() ? "true" : "false");
        return true;
    }
    if (v.isString()) {
        quoteJsonString(rtStringUnits(v.asString<StringHeader>()), out);
        return true;
    }
    // 25.5.2.2 step 10: a BigInt is a TypeError, not `null` and not its digits.
    // JSON has one number type and it is a double, so writing a BigInt out
    // would silently lose exactly the values the type exists to carry. A
    // program that wants one serialized gives BigInt.prototype a `toJSON` or
    // passes a replacer, both of which run before this step.
    if (v.isBigInt()) {
        rtThrowTypeError("Do not know how to serialize a BigInt");
        return false;
    }
    if (isNumberLike(v)) {
        const double d = numberOf(v);
        if (!std::isfinite(d)) {
            // NaN and both infinities have no JSON spelling, and `null` is
            // what 25.5.2.3 step 10 substitutes rather than failing. `-0`
            // needs no case of its own: ToString(-0) is already "0".
            appendAscii(out, "null");
            return true;
        }
        char buf[40];
        const size_t len = formatJsNumber(d, buf);
        appendAscii(out, std::string(buf, len));
        return true;
    }
    if (v.isObject() && !isCallable(v)) {
        if (isArray(v)) {
            return serializeArray(state, value, v.asObject<ArrayHeader>()->length, out);
        }
        // Which kind this is decides between two different right answers, so
        // the question is asked as a list and not as "is it plain". 25.5.2.4
        // asks for EnumerableOwnPropertyNames; `{}` is the answer only for a
        // kind that genuinely HAS none, and a kind that has some must walk
        // them. Getting that backwards is invisible in the output — `{}` is
        // well-formed JSON either way — which is why the kinds are named here
        // rather than left to a default.
        switch (v.asObject<HeapObjectHeader>()->flags) {
            // A module namespace: 10.4.6.5 gives every export
            // `enumerable: true`. A typed array: 10.4.5.3 makes every
            // integer-indexed element an own enumerable property. Both halves
            // of the walk below already answer for each of them —
            // `bronze_object_keys` returns the keys and the Get reads the
            // value — which is why `Object.entries` was right about both while
            // this reported them empty.
            //
            // A Map, a Set, the weak pair, a WeakRef, a FinalizationRegistry,
            // an ArrayBuffer and a DataView are plain objects here too: their
            // ENTRIES, targets and bytes live in internal slots and are not
            // properties, so 25.5.2.4's EnumerableOwnPropertyNames never sees
            // them and `{}` is what an empty one serializes to — the classic
            // surprise in every engine. An ordinary property ASSIGNED to the
            // collection IS an own enumerable key and does appear, which is
            // why the object serializer is the whole answer rather than a
            // literal `{}`.
            case BRONZE_ABI_OBJ_FLAGS_PLAIN: {
                auto* obj = v.asObject<ObjectHeader>();
                if (obj->shape && obj->shape->prototypeValue().isNull()) {
                    Rooted<Value> tagKey{rtMakeString("__isRawJSON__")};
                    Rooted<Value> rawKey{rtMakeString("rawJSON")};
                    auto* liveObj = value.get().asObject<ObjectHeader>();
                    PropertyInfo tagInfo;
                    PropertyInfo rawInfo;
                    if (liveObj->shape->lookupProperty(
                            PropertyKey::forString(tagKey.get().asString<StringHeader>()),
                            tagInfo) &&
                        liveObj->shape->lookupProperty(
                            PropertyKey::forString(rawKey.get().asString<StringHeader>()),
                            rawInfo)) {
                        Value rawVal = liveObj->getSlot(rawInfo.slot);
                        if (rawVal.isString()) {
                            Units rawUnits = rtStringUnits(rawVal.asString<StringHeader>());
                            out.insert(out.end(), rawUnits.begin(), rawUnits.end());
                            return true;
                        }
                    }
                }
                return serializeObject(state, value, out);
            }
            case ModuleNamespaceHeader::kFlags:
            case TypedArrayHeader::kFlags:
            case ArrayBufferHeader::kFlags:
            case DataViewHeader::kFlags:
            // A RegExp's one own property, `lastIndex`, is non-enumerable
            // (22.2.4.1), so it serializes as its expandos: `{}` for the
            // ordinary one, exactly as the object serializer answers.
            case HeapKind::RegExp:
                return serializeObject(state, value, out);
            // A Proxy is whatever its target chain says it is, read through
            // its traps — never `{}` and never a fatal: a proxy is an
            // ordinary value a program hands to JSON.stringify all the time
            // (a reactive store, a logging wrapper).
            case ProxyHeader::kFlags:
                return serializeProxy(state, value, out);
            // An iteration record and an environment are bronze's own, and a
            // program has no expression that hands one to JSON.stringify.
            // Reaching here means the value came from somewhere this list has
            // not considered, and `{}` would bury that.
            default:
                rtThrowTypeError(std::string("JSON.stringify of ") + rtObjectKindName(v) +
                                 " is not supported");
        }
    }
    return false;  // undefined, a function, or a symbol
}

// ---- Fast compact serializer (no replacer, no space) -----------------------
// Writes directly into one flat Latin-1 buffer (widening to UTF-16 only on a
// code unit > 0xFF) with zero GC allocations until the final result string, so
// raw pointers stay valid for the entire walk. Any exotic case (accessors,
// proxies, custom prototypes, wrappers, BigInt, toJSON, numeric-index object
// keys, circular refs) bails cleanly to the spec-complete slow path above.

constexpr uint8_t kJsonEscapeFlags[256] = {
    1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1, 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,
    0,0,1,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
};

struct JsonOutBuf {
    bool wide = false;
    char inlineBuf[2048];
    char* lat = inlineBuf;
    size_t latLen = 0;
    size_t latCap = sizeof(inlineBuf);
    std::vector<uint16_t> u16;

    ~JsonOutBuf() {
        if (lat != inlineBuf) std::free(lat);
    }
    JsonOutBuf() = default;
    JsonOutBuf(const JsonOutBuf&) = delete;
    JsonOutBuf& operator=(const JsonOutBuf&) = delete;

    struct Mark {
        size_t len;
        bool wasWide;
    };
    Mark mark() const noexcept { return {wide ? u16.size() : latLen, wide}; }
    void rewind(Mark m) noexcept {
        if (wide) {
            if (!m.wasWide) {
                wide = false;
                latLen = m.len;
                u16.clear();
            } else {
                u16.resize(m.len);
            }
        } else {
            latLen = m.len;
        }
    }

    void ensureLat(size_t extra) {
        if (latLen + extra <= latCap) return;
        size_t nextCap = latCap * 2;
        if (nextCap < latLen + extra) nextCap = latLen + extra;
        char* next = static_cast<char*>(std::malloc(nextCap));
        if (!next) rtThrowRangeError("Invalid string length");
        std::memcpy(next, lat, latLen);
        if (lat != inlineBuf) std::free(lat);
        lat = next;
        latCap = nextCap;
    }

    void widen() {
        wide = true;
        u16.reserve(latLen * 2 + 64);
        for (size_t i = 0; i < latLen; ++i) {
            u16.push_back(static_cast<unsigned char>(lat[i]));
        }
    }

    inline void pushAscii(char c) {
        if (!wide) {
            if (latLen == latCap) ensureLat(1);
            lat[latLen++] = c;
        } else {
            u16.push_back(static_cast<uint8_t>(c));
        }
    }

    inline void appendAscii(const char* s, size_t n) {
        if (!wide) {
            ensureLat(n);
            std::memcpy(lat + latLen, s, n);
            latLen += n;
        } else {
            const size_t base = u16.size();
            u16.resize(base + n);
            uint16_t* dst = u16.data() + base;
            for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(s[i]);
        }
    }

    void appendU16Raw(const uint16_t* s, size_t n) {
        if (!wide) widen();
        u16.insert(u16.end(), s, s + n);
    }

    void appendEscapedCtrl(uint16_t c) {
        static constexpr char kHex[] = "0123456789abcdef";
        switch (c) {
            case 0x08: appendAscii("\\b", 2); return;
            case 0x09: appendAscii("\\t", 2); return;
            case 0x0A: appendAscii("\\n", 2); return;
            case 0x0C: appendAscii("\\f", 2); return;
            case 0x0D: appendAscii("\\r", 2); return;
            case 0x22: appendAscii("\\\"", 2); return;
            case 0x5C: appendAscii("\\\\", 2); return;
            default: break;
        }
        char esc[6] = {'\\', 'u', kHex[(c >> 12) & 0xF], kHex[(c >> 8) & 0xF],
                       kHex[(c >> 4) & 0xF], kHex[c & 0xF]};
        appendAscii(esc, 6);
    }

    void appendQuotedLatin1(const uint8_t* p, size_t len) {
        pushAscii('"');
        size_t i = 0;
        while (i < len) {
            size_t run = i;
            while (run < len && !kJsonEscapeFlags[p[run]]) ++run;
            if (run > i) appendAscii(reinterpret_cast<const char*>(p + i), run - i);
            if (run < len) {
                appendEscapedCtrl(p[run]);
                i = run + 1;
            } else {
                break;
            }
        }
        pushAscii('"');
    }

    void appendQuotedString(const StringHeader* s) {
        const size_t len = s->getLength();
        if (s->isLatin1()) {
            appendQuotedLatin1(reinterpret_cast<const uint8_t*>(s->latin1Data()), len);
            return;
        }
        const uint16_t* u = s->utf16Data();
        pushAscii('"');
        for (size_t i = 0; i < len; ++i) {
            const uint16_t c = u[i];
            if (c <= 0xFF) {
                if (kJsonEscapeFlags[c]) {
                    appendEscapedCtrl(c);
                } else if (!wide) {
                    if (latLen == latCap) ensureLat(1);
                    lat[latLen++] = static_cast<char>(c);
                } else {
                    u16.push_back(c);
                }
                continue;
            }
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < len && u[i + 1] >= 0xDC00 &&
                u[i + 1] <= 0xDFFF) {
                if (!wide) widen();
                u16.push_back(c);
                u16.push_back(u[i + 1]);
                ++i;
                continue;
            }
            if (c >= 0xD800 && c <= 0xDFFF) {
                appendEscapedCtrl(c);
                continue;
            }
            if (!wide) widen();
            u16.push_back(c);
        }
        pushAscii('"');
    }

    void appendInt64(int64_t n) {
        char buf[24];
        char* end = buf + sizeof(buf);
        char* p = end;
        uint64_t mag = n < 0 ? (~static_cast<uint64_t>(n) + 1u) : static_cast<uint64_t>(n);
        do {
            *--p = static_cast<char>('0' + (mag % 10u));
            mag /= 10u;
        } while (mag != 0);
        if (n < 0) *--p = '-';
        appendAscii(p, static_cast<size_t>(end - p));
    }

    void appendDouble(double d) {
        if (!std::isfinite(d)) {
            appendAscii("null", 4);
            return;
        }
        constexpr double kExactInt = 9007199254740992.0;
        if (d > -kExactInt && d < kExactInt) {
            const auto whole = static_cast<int64_t>(d);
            if (static_cast<double>(whole) == d) {
                appendInt64(whole);
                return;
            }
        }
        char buf[40];
        const size_t len = formatJsNumber(d, buf);
        appendAscii(buf, len);
    }

    Value finish() const {
        if (!wide) {
            return Value::fromString(
                StringHeader::createLatin1(rtHeap(), lat, static_cast<uint32_t>(latLen)));
        }
        return Value::fromString(
            StringHeader::createUTF16(rtHeap(), u16.data(), static_cast<uint32_t>(u16.size())));
    }
};

struct ShapeJsonField {
    uint32_t slot = 0;
    bool wideKey = false;
    std::string quotedLat;         // `"key":`
    std::vector<uint16_t> quotedU16;
};

struct ShapeJsonPlan {
    bool fastOk = false;
    std::vector<ShapeJsonField> fields;
};

struct ShapeJsonCache {
    NonMovingArena* arena = nullptr;
    std::unordered_map<const Shape*, ShapeJsonPlan> plans;
};

thread_local ShapeJsonCache g_shapeJsonCache;

const ShapeJsonPlan& getShapeJsonPlan(const Shape* shape) {
    NonMovingArena* curArena = &rtArena();
    if (g_shapeJsonCache.arena != curArena) {
        g_shapeJsonCache.plans.clear();
        g_shapeJsonCache.arena = curArena;
    } else if (g_shapeJsonCache.plans.size() > 4096) {
        g_shapeJsonCache.plans.clear();
    }
    auto [it, inserted] = g_shapeJsonCache.plans.emplace(shape, ShapeJsonPlan{});
    if (!inserted) return it->second;

    ShapeJsonPlan& plan = it->second;
    std::vector<const Shape*> chain;
    for (const Shape* s = shape; s && s->key.valid(); s = s->parent) {
        if (s->accessor) return plan;  // getter could run arbitrary JS
        if (s->key.isString()) {
            const StringHeader* ks = s->key.string();
            if (ks->equalsASCII("toJSON")) return plan;
            if (s->enumerable && ks->getLength() > 0) {
                const uint16_t c0 = ks->charCodeAt(0);
                if (c0 >= '0' && c0 <= '9') return plan;  // possible array-index key ordering
            }
        }
        if (s->enumerable && s->key.isString()) chain.push_back(s);
    }

    plan.fields.reserve(chain.size());
    for (size_t i = chain.size(); i > 0; --i) {
        const Shape* node = chain[i - 1];
        const StringHeader* ks = node->key.string();
        JsonOutBuf kb;
        kb.appendQuotedString(ks);
        kb.pushAscii(':');
        ShapeJsonField f;
        f.slot = node->slot_index;
        f.wideKey = kb.wide;
        if (!kb.wide) {
            f.quotedLat.assign(kb.lat, kb.latLen);
        } else {
            f.quotedU16 = std::move(kb.u16);
        }
        plan.fields.push_back(std::move(f));
    }
    plan.fastOk = true;
    return plan;
}

bool protoChainMayHaveToJson(Value proto, PropertyKey toJsonKey) {
    if (!proto.isObject()) return false;
    auto* cur = proto.asObject<ObjectHeader>();
    for (int depth = 0; depth < 8 && cur; ++depth) {
        if (cur->header.flags != HeapKind::Plain || !cur->shape) return true;
        PropertyInfo info;
        if (cur->shape->lookupProperty(toJsonKey, info)) return true;
        Value added;
        if (rtIntrinsicAdditionGet(cur, toJsonKey, added)) return true;
        Value next = cur->shape->prototypeValue();
        if (next.isNull()) return false;
        if (!next.isObject()) return true;
        cur = next.asObject<ObjectHeader>();
    }
    return true;
}

enum class FastWrite : uint8_t { Ok, Omitted, Fallback };

struct FastStringifyCtx {
    uint64_t objectProtoBits = 0;
    bool objectProtoHasToJson = true;
    bool arrayProtoHasToJson = true;
    std::vector<const void*> stack;
};

FastWrite fastSerializeValue(FastStringifyCtx& ctx, Value v, JsonOutBuf& out) {
    if (v.isInt32()) {
        out.appendInt64(static_cast<int32_t>(v.payload()));
        return FastWrite::Ok;
    }
    if (v.isNumber()) {
        out.appendDouble(v.asNumber());
        return FastWrite::Ok;
    }
    if (v.isString()) {
        out.appendQuotedString(v.asString<StringHeader>());
        return FastWrite::Ok;
    }
    if (v.isBool()) {
        if (v.asBool()) out.appendAscii("true", 4);
        else out.appendAscii("false", 5);
        return FastWrite::Ok;
    }
    if (v.isNull()) {
        out.appendAscii("null", 4);
        return FastWrite::Ok;
    }
    if (v.isUndefined() || v.isSymbol()) {
        return FastWrite::Omitted;
    }
    if (!v.isObject()) {
        return FastWrite::Fallback;  // BigInt, etc.
    }
    rtCheckNativeStack();
    const auto* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags == HeapKind::Function) return FastWrite::Omitted;
    if (hdr->flags == HeapKind::Array) {
        if (ctx.arrayProtoHasToJson) return FastWrite::Fallback;
        const auto* arr = v.asObject<ArrayHeader>();
        if (!arr->isBare() || arr->hasExoticElements()) return FastWrite::Fallback;
        for (const void* p : ctx.stack) {
            if (p == arr) return FastWrite::Fallback;
        }
        ctx.stack.push_back(arr);
        out.pushAscii('[');
        const uint32_t len = arr->length;
        const Value* elems = arr->elementsData();
        const bool chainHoldsIndex = rtArrayChainHoldsIndex(v);
        for (uint32_t i = 0; i < len; ++i) {
            if (i != 0) out.pushAscii(',');
            Value elem = elems ? elems[i] : Value::fromHole();
            if (elem.isHole()) {
                if (chainHoldsIndex) {
                    ctx.stack.pop_back();
                    return FastWrite::Fallback;
                }
                out.appendAscii("null", 4);
                continue;
            }
            const FastWrite r = fastSerializeValue(ctx, elem, out);
            if (r == FastWrite::Omitted) {
                out.appendAscii("null", 4);
            } else if (r == FastWrite::Fallback) {
                ctx.stack.pop_back();
                return FastWrite::Fallback;
            }
        }
        out.pushAscii(']');
        ctx.stack.pop_back();
        return FastWrite::Ok;
    }
    if (hdr->flags == HeapKind::Plain) {
        if (ctx.objectProtoHasToJson) return FastWrite::Fallback;
        const auto* obj = v.asObject<ObjectHeader>();
        if (!obj->isBarePlain()) return FastWrite::Fallback;
        const Shape* sh = obj->shape;
        if (!sh || sh->dict || sh->uncacheable || !sh->root ||
            sh->root->prototype.rawBits() != ctx.objectProtoBits) {
            return FastWrite::Fallback;
        }
        const ShapeJsonPlan& plan = getShapeJsonPlan(sh);
        if (!plan.fastOk) return FastWrite::Fallback;
        for (const void* p : ctx.stack) {
            if (p == obj) return FastWrite::Fallback;
        }
        ctx.stack.push_back(obj);
        out.pushAscii('{');
        bool wroteAny = false;
        for (const ShapeJsonField& f : plan.fields) {
            const Value fv = obj->getSlot(f.slot);
            if (fv.isUndefined() || fv.isSymbol()) continue;
            if (fv.isObject() && fv.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
                continue;
            }
            const JsonOutBuf::Mark m = out.mark();
            if (wroteAny) out.pushAscii(',');
            if (!f.wideKey) out.appendAscii(f.quotedLat.data(), f.quotedLat.size());
            else out.appendU16Raw(f.quotedU16.data(), f.quotedU16.size());
            const FastWrite r = fastSerializeValue(ctx, fv, out);
            if (r == FastWrite::Ok) {
                wroteAny = true;
            } else if (r == FastWrite::Omitted) {
                out.rewind(m);
            } else {
                ctx.stack.pop_back();
                return FastWrite::Fallback;
            }
        }
        out.pushAscii('}');
        ctx.stack.pop_back();
        return FastWrite::Ok;
    }
    return FastWrite::Fallback;
}

}  // namespace

Value rtJsonStringify(Value value, Value replacer, Value space) {
    Rooted<Value> valueRoot{value};
    Rooted<Value> replacerRoot{replacer};
    Rooted<Value> spaceRoot{space};

    // Fast compact path: no replacer function/array and no space formatting.
    if (!isCallable(replacerRoot.get()) && !isArray(replacerRoot.get()) &&
        (spaceRoot.get().isUndefined() || spaceRoot.get().isNull() || spaceRoot.get().isBool())) {
        FastStringifyCtx fctx;
        const Value objProto = rtObjectPrototype();
        const Value arrProto = rtArrayPrototypeObjectIfBuilt();
        fctx.objectProtoBits = objProto.rawBits();
        static thread_local NonMovingArena* s_toJsonArena = nullptr;
        static thread_local StringHeader* s_toJsonStr = nullptr;
        if (s_toJsonArena != &rtArena()) {
            s_toJsonArena = &rtArena();
            s_toJsonStr = StringHeader::adoptIntoArena(
                *s_toJsonArena, StringHeader::createFromUTF8InArena(*s_toJsonArena, "toJSON"));
        }
        const PropertyKey toJsonKey = PropertyKey::forString(s_toJsonStr);
        fctx.objectProtoHasToJson = protoChainMayHaveToJson(objProto, toJsonKey);
        fctx.arrayProtoHasToJson =
            fctx.objectProtoHasToJson ||
            (arrProto.isObject() && protoChainMayHaveToJson(arrProto, toJsonKey));

        JsonOutBuf out;
        const FastWrite fw = fastSerializeValue(fctx, valueRoot.get(), out);
        if (fw == FastWrite::Ok) return out.finish();
        if (fw == FastWrite::Omitted) return Value::fromUndefined();
    }

    State state;

    if (isCallable(replacerRoot.get())) {
        state.replacer = replacerRoot.slot_ptr();
    } else if (isArray(replacerRoot.get())) {
        // 25.5.2.1 step 4.b: an ARRAY replacer is a property allow-list, in
        // its own order, with duplicates removed.
        state.hasPropertyList = true;
        const uint32_t count = replacerRoot.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < count; ++i) {
            Rooted<Value> item{replacerRoot.get().asObject<ArrayHeader>()->getElem(i)};
            if (Value prim; rtWrapperPrimitive(item.get(), prim) && !prim.isBool()) {
                item.set(prim);
            }
            if (!item.get().isString() && !isNumberLike(item.get())) continue;
            Rooted<Value> asString{rtValueToString(item.get())};
            Units key = rtStringUnits(asString.get().asString<StringHeader>());
            bool seen = false;
            for (const Units& existing : state.propertyList) {
                if (existing == key) seen = true;
            }
            if (!seen) state.propertyList.push_back(std::move(key));
        }
    }

    // 25.5.2.1 steps 5, 6 and 7: unwrap a Number or String wrapper first; a
    // number gives that many spaces, clamped to [0, 10]; a string gives its
    // first ten code units; anything else gives none.
    if (Value prim; rtWrapperPrimitive(spaceRoot.get(), prim) && !prim.isBool()) {
        spaceRoot.set(prim);
    }
    if (isNumberLike(spaceRoot.get())) {
        double n = std::trunc(numberOf(spaceRoot.get()));
        if (!std::isfinite(n)) {
            n = n > 0 ? 10.0 : 0.0;
        }
        if (n < 1.0) n = 0.0;
        if (n > 10.0) n = 10.0;
        for (int i = 0; i < static_cast<int>(n); ++i) state.gap.push_back(u' ');
    } else if (spaceRoot.get().isString()) {
        Units text = rtStringUnits(spaceRoot.get().asString<StringHeader>());
        if (text.size() > 10) text.resize(10);
        state.gap = std::move(text);
    }

    // The wrapper of step 9 is real rather than simulated: the replacer is
    // called with it as the receiver and with the empty key, and a replacer
    // that reads `this[""]` must see the value.
    Rooted<Value> wrapper{Value(bronze_create_object())};
    Rooted<Value> emptyKey{rtMakeString("")};
    bronze_elem_set(wrapper.get().rawBits(), emptyKey.get().rawBits(), valueRoot.get().rawBits(), /*strict=*/false);

    Units out;
    if (!serializeProperty(state, Units{}, wrapper, out)) {
        // `undefined` at the root stays `undefined` rather than becoming the
        // string "undefined": `JSON.stringify(undefined)` and
        // `JSON.stringify(function () {})` both answer the value, which is
        // what lets a caller test for it.
        return Value::fromUndefined();
    }
    return rtStringFromUnits(out);
}

}  // namespace bronze::runtime
