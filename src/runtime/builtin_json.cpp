// The `JSON` namespace — ECMA-262 25.5, and the JavaScript half of it.
//
// The grammar half is `src/json`, a module with no idea bronze's value model
// exists: it turns code units into a tree and rejects everything JavaScript
// allows and JSON does not. That split is a module-isolation decision and not
// an afterthought: JSON's grammar is not JavaScript's, so it cannot borrow
// `src/parse`, and a parser that can be
// driven without a heap is a parser whose rejections can be pinned directly in
// `tests/json`.
//
// What is left here is the conversion — tree to JavaScript values, in a shape
// the collector can survive — plus the reviver, plus the namespace object.

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "json/json.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/slot_repr.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

bool isCallable(Value v) { return rtIsCallableValue(v); }

// A number's whole text [p, end) as a double, false where it is not one.
// libc++ reads floating point in from_chars from LLVM 20 on: the older one
// Xcode ships resolves the call to its deleted bool overload, and there the
// caller's strtod reads every number.
bool decimalFromChars(const char* p, const char* end, double& d) {
#if defined(_LIBCPP_VERSION) && _LIBCPP_VERSION < 200000
    (void)p;
    (void)end;
    (void)d;
    return false;
#else
    auto [ptr, ec] = std::from_chars(p, end, d);
    return ec == std::errc{} && ptr == end;
#endif
}

// Direct zero-AST streaming JSON parser over raw Latin-1 (`uint8_t`) or
// UTF-16 (`uint16_t`) code units. Preserves exact RFC 8259 / ECMA-262 25.5.1
// grammar and error handling while constructing Bronze JS values directly,
// using fast integer / `std::from_chars` number parsing and a per-parse
// `(Shape*, keyHash) -> Shape*` transition cache to skip key allocations and
// shape lookups on repeated JSON object schemas.
template <typename CharT>
class DirectJsonParser {
public:
    DirectJsonParser(const CharT* data, size_t size, std::string& error)
        : data_(data), size_(size), error_(error) {
        std::memset(transCache_, 0, sizeof(transCache_));
        objRootShape_ = rtRootShapeForPrototype(rtObjectPrototype());
    }

    bool parseText(Value& out) {
        skipWhitespace();
        if (!parseValue(out)) return false;
        skipWhitespace();
        if (pos_ != size_) {
            fail("unexpected text after the end of the JSON value");
            return false;
        }
        return true;
    }

private:
    static constexpr uint32_t kMaxDepth = 512;
    static constexpr size_t kTransCacheSize = 256;

    struct TransCacheEntry {
        Shape* from;
        uint32_t hash;
        Shape* to;
    };

    const CharT* data_;
    size_t size_;
    std::string& error_;
    size_t pos_ = 0;
    uint32_t depth_ = 0;
    Shape* objRootShape_ = nullptr;
    std::vector<uint16_t> strScratch_;
    std::vector<char> latScratch_;
    TransCacheEntry transCache_[kTransCacheSize];

    inline bool atEnd() const noexcept { return pos_ >= size_; }
    inline CharT peek() const noexcept { return pos_ < size_ ? data_[pos_] : CharT{0}; }

    void fail(const char* what) {
        if (!error_.empty()) return;
        error_ = "Unexpected token in JSON at position " + std::to_string(pos_) + ": " + what;
    }

    inline void skipWhitespace() noexcept {
        while (pos_ < size_) {
            const CharT c = data_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
                continue;
            }
            return;
        }
    }

    bool matchWord(const char* word, size_t len) noexcept {
        if (size_ - pos_ < len) return false;
        for (size_t i = 0; i < len; ++i) {
            if (data_[pos_ + i] != static_cast<uint8_t>(word[i])) return false;
        }
        pos_ += len;
        return true;
    }

    bool unexpected() {
        const CharT c = peek();
        const char* what = "a JSON value was expected";
        if (c == '\'') what = "a string must be double-quoted";
        else if (c == '+' || c == '.') what = "a JSON number has no leading '+' or '.'";
        else if (c == '/') what = "JSON has no comments";
        else if (c == ']' || c == '}') what = "a trailing comma is not a JSON value";
        fail(what);
        return false;
    }

    static inline bool hexDigit(CharT c, uint32_t& out) noexcept {
        if (c >= '0' && c <= '9') out = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') out = static_cast<uint32_t>(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') out = static_cast<uint32_t>(c - 'A') + 10;
        else return false;
        return true;
    }

    static inline uint32_t hashSpan(const CharT* p, size_t len) noexcept {
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < len; ++i) {
            h ^= static_cast<uint32_t>(p[i]);
            h *= 16777619u;
        }
        return h ? h : 1u;
    }

    static inline bool spanEqualsString(const CharT* p, size_t len,
                                        const StringHeader* s) noexcept {
        if (s->getLength() != len) return false;
        if constexpr (sizeof(CharT) == 1) {
            if (s->isLatin1()) return std::memcmp(p, s->latin1Data(), len) == 0;
            const uint16_t* u = s->utf16Data();
            for (size_t i = 0; i < len; ++i) {
                if (u[i] != p[i]) return false;
            }
            return true;
        } else {
            if (s->isUTF16()) return std::memcmp(p, s->utf16Data(), len * 2) == 0;
            const uint8_t* l = reinterpret_cast<const uint8_t*>(s->latin1Data());
            for (size_t i = 0; i < len; ++i) {
                if (l[i] != p[i]) return false;
            }
            return true;
        }
    }

    Value makeStringFromSpan(const CharT* p, size_t len, bool anyWide) {
        if (len == 0) return Value::fromString(StringHeader::emptyInArena(rtArena()));
        if (len == 1 && p[0] <= 0xFF) {
            return Value::fromString(
                StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(p[0])));
        }
        if constexpr (sizeof(CharT) == 1) {
            return Value::fromString(StringHeader::createLatin1(
                rtHeap(), reinterpret_cast<const char*>(p), static_cast<uint32_t>(len)));
        } else {
            if (!anyWide) {
                latScratch_.resize(len);
                for (size_t i = 0; i < len; ++i) latScratch_[i] = static_cast<char>(p[i]);
                return Value::fromString(StringHeader::createLatin1(
                    rtHeap(), latScratch_.data(), static_cast<uint32_t>(len)));
            }
            return Value::fromString(
                StringHeader::createUTF16(rtHeap(), p, static_cast<uint32_t>(len)));
        }
    }

    Value makeStringFromScratch(bool anyWide) {
        const size_t len = strScratch_.size();
        if (len == 0) return Value::fromString(StringHeader::emptyInArena(rtArena()));
        if (len == 1 && strScratch_[0] <= 0xFF) {
            return Value::fromString(
                StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(strScratch_[0])));
        }
        if (!anyWide) {
            latScratch_.resize(len);
            for (size_t i = 0; i < len; ++i) latScratch_[i] = static_cast<char>(strScratch_[i]);
            return Value::fromString(StringHeader::createLatin1(
                rtHeap(), latScratch_.data(), static_cast<uint32_t>(len)));
        }
        return Value::fromString(StringHeader::createUTF16(
            rtHeap(), strScratch_.data(), static_cast<uint32_t>(len)));
    }

    // Scans a JSON string literal starting at opening `"`. On the fast
    // unescaped path sets `escaped = false`, `spanStart`, `spanLen`, `anyWide`
    // without copying. On escapes decodes into `strScratch_` (`escaped = true`).
    bool scanString(bool& escaped, size_t& spanStart, size_t& spanLen, bool& anyWide) {
        ++pos_;  // opening '"'
        const size_t start = pos_;
        anyWide = false;
        while (pos_ < size_) {
            const CharT c = data_[pos_];
            if (c == '"') {
                escaped = false;
                spanStart = start;
                spanLen = pos_ - start;
                ++pos_;
                return true;
            }
            if (c == '\\') break;
            if (c < 0x20) {
                fail("a control character must be escaped inside a JSON string");
                return false;
            }
            if constexpr (sizeof(CharT) == 2) {
                if (c > 0xFF) anyWide = true;
            }
            ++pos_;
        }
        if (atEnd()) {
            fail("the string was not closed before the end of the input");
            return false;
        }
        escaped = true;
        strScratch_.clear();
        for (size_t i = start; i < pos_; ++i) strScratch_.push_back(data_[i]);
        for (;;) {
            if (atEnd()) {
                fail("the string was not closed before the end of the input");
                return false;
            }
            const CharT c = data_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c < 0x20) {
                fail("a control character must be escaped inside a JSON string");
                return false;
            }
            if (c != '\\') {
                if constexpr (sizeof(CharT) == 2) {
                    if (c > 0xFF) anyWide = true;
                }
                strScratch_.push_back(c);
                ++pos_;
                continue;
            }
            ++pos_;
            if (atEnd()) {
                fail("the string ended inside an escape");
                return false;
            }
            const CharT e = data_[pos_++];
            switch (e) {
                case '"': strScratch_.push_back('"'); break;
                case '\\': strScratch_.push_back('\\'); break;
                case '/': strScratch_.push_back('/'); break;
                case 'b': strScratch_.push_back('\b'); break;
                case 'f': strScratch_.push_back('\f'); break;
                case 'n': strScratch_.push_back('\n'); break;
                case 'r': strScratch_.push_back('\r'); break;
                case 't': strScratch_.push_back('\t'); break;
                case 'u': {
                    if (size_ - pos_ < 4) {
                        fail("\\u needs four hexadecimal digits");
                        return false;
                    }
                    uint32_t value = 0;
                    for (int i = 0; i < 4; ++i) {
                        uint32_t digit = 0;
                        if (!hexDigit(data_[pos_ + static_cast<size_t>(i)], digit)) {
                            fail("\\u needs four hexadecimal digits");
                            return false;
                        }
                        value = (value << 4) | digit;
                    }
                    pos_ += 4;
                    if (value > 0xFF) anyWide = true;
                    strScratch_.push_back(static_cast<uint16_t>(value));
                    break;
                }
                default:
                    fail("that escape is not one JSON defines");
                    return false;
            }
        }
    }

    bool parseNumber(Value& out) {
        const size_t start = pos_;
        bool neg = false;
        if (peek() == '-') {
            neg = true;
            ++pos_;
        }
        if (atEnd() || peek() < '0' || peek() > '9') {
            fail("a digit was expected in a JSON number");
            return false;
        }
        uint64_t intMag = 0;
        size_t intDigits = 0;
        if (peek() == '0') {
            ++pos_;
            intDigits = 1;
            if (!atEnd() && peek() >= '0' && peek() <= '9') {
                fail("a JSON number has no leading zero");
                return false;
            }
        } else {
            while (pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '9') {
                if (intDigits < 16) intMag = intMag * 10u + static_cast<uint32_t>(data_[pos_] - '0');
                ++intDigits;
                ++pos_;
            }
        }
        bool isFloat = false;
        if (pos_ < size_ && data_[pos_] == '.') {
            isFloat = true;
            ++pos_;
            if (atEnd() || peek() < '0' || peek() > '9') {
                fail("a digit was expected after the decimal point");
                return false;
            }
            while (pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
        }
        if (pos_ < size_ && (data_[pos_] == 'e' || data_[pos_] == 'E')) {
            isFloat = true;
            ++pos_;
            if (pos_ < size_ && (data_[pos_] == '+' || data_[pos_] == '-')) ++pos_;
            if (atEnd() || peek() < '0' || peek() > '9') {
                fail("a digit was expected in the exponent");
                return false;
            }
            while (pos_ < size_ && data_[pos_] >= '0' && data_[pos_] <= '9') ++pos_;
        }
        if (!isFloat && intDigits <= 15) {
            const double d = neg ? -static_cast<double>(intMag) : static_cast<double>(intMag);
            out = Value::fromDouble(d);
            return true;
        }
        const size_t len = pos_ - start;
        double d = 0.0;
        if constexpr (sizeof(CharT) == 1) {
            const char* p = reinterpret_cast<const char*>(data_ + start);
            if (!decimalFromChars(p, p + len, d)) {
                std::string tmp(p, len);
                d = std::strtod(tmp.c_str(), nullptr);
            }
        } else {
            char stackBuf[128] = {};
            std::string heapBuf;
            char* buf = stackBuf;
            if (len >= sizeof(stackBuf)) {
                heapBuf.resize(len);
                buf = heapBuf.data();
            }
            for (size_t i = 0; i < len; ++i) buf[i] = static_cast<char>(data_[start + i]);
            if (!decimalFromChars(buf, buf + len, d)) {
                if (len < sizeof(stackBuf)) buf[len] = '\0';
                d = std::strtod(len < sizeof(stackBuf) ? stackBuf : heapBuf.c_str(), nullptr);
            }
        }
        out = Value::fromDouble(d);
        return true;
    }

    bool parseObject(Value& out) {
        if (++depth_ > kMaxDepth) {
            --depth_;
            fail("the JSON value nests too deeply");
            return false;
        }
        ++pos_;  // '{'
        Rooted<Value> obj{
            Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), objRootShape_))};
        skipWhitespace();
        if (peek() == '}') {
            ++pos_;
            --depth_;
            out = obj.get();
            return true;
        }
        for (;;) {
            skipWhitespace();
            if (peek() != '"') {
                --depth_;
                fail("an object key must be a double-quoted string");
                return false;
            }
            bool keyEscaped = false;
            size_t keyStart = 0;
            size_t keyLen = 0;
            bool keyWide = false;
            if (!scanString(keyEscaped, keyStart, keyLen, keyWide)) {
                --depth_;
                return false;
            }
            // If key was escaped, materialize it now before recursive parseValue
            // overwrites strScratch_.
            Rooted<Value> escapedKey{Value::fromUndefined()};
            if (keyEscaped) escapedKey.set(makeStringFromScratch(keyWide));

            skipWhitespace();
            if (peek() != ':') {
                --depth_;
                fail("':' was expected after an object key");
                return false;
            }
            ++pos_;
            skipWhitespace();
            Value rawVal;
            if (!parseValue(rawVal)) {
                --depth_;
                return false;
            }
            Rooted<Value> val{rawVal};

            // Fast shape-transition path: reuse cached (curShape, key) edge
            // without allocating a key string or calling setProp.
            bool storedFast = false;
            ObjectHeader* o = obj.get().asObject<ObjectHeader>();
            Shape* curShape = o->shape;
            uint32_t kh = 0;
            size_t cacheIdx = 0;
            if (!keyEscaped && curShape && !curShape->isDictionary()) {
                kh = hashSpan(data_ + keyStart, keyLen);
                cacheIdx = (kh ^ static_cast<uint32_t>(reinterpret_cast<uintptr_t>(curShape) >> 4)) &
                           (kTransCacheSize - 1);
                const TransCacheEntry& ce = transCache_[cacheIdx];
                if (ce.from == curShape && ce.hash == kh && ce.to != nullptr) {
                    Shape* next = ce.to;
                    if (next->key.isString() &&
                        spanEqualsString(data_ + keyStart, keyLen, next->key.string()) &&
                        !next->used_as_prototype && !next->accessor && next->enumerable &&
                        next->writable && next->configurable &&
                        slotReprFits(next->repr, val.get())) {
                        if (next->slot_index >= ObjectHeader::kOverflowSlot) {
                            const uint32_t need = next->slot_index - ObjectHeader::kOverflowSlot + 1;
                            if (need > o->overflowCapacity()) {
                                o = ObjectHeader::ensureOverflow(rtHeap(), obj, need);
                            }
                        }
                        o->shape = next;
                        const Value sv = (next->repr == SlotRepr::Double)
                                             ? slotReprCanonicalize(val.get())
                                             : val.get();
                        o->rawSetSlot(next->slot_index, sv);
                        storedFast = true;
                    }
                }
            }
            if (!storedFast) {
                Rooted<Value> keyStr{keyEscaped ? escapedKey.get()
                                                : makeStringFromSpan(data_ + keyStart, keyLen, keyWide)};
                obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), keyStr, val,
                                                            /*ic=*/nullptr, /*enumerable=*/true,
                                                            /*defineOwn=*/true);
                if (!keyEscaped && curShape && !curShape->isDictionary()) {
                    Shape* next = obj.get().asObject<ObjectHeader>()->shape;
                    if (next && !next->isDictionary() && next->parent == curShape &&
                        !next->used_as_prototype && !next->accessor && next->enumerable &&
                        next->writable && next->configurable) {
                        transCache_[cacheIdx] = TransCacheEntry{curShape, kh, next};
                    }
                }
            }

            skipWhitespace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                --depth_;
                out = obj.get();
                return true;
            }
            --depth_;
            fail("',' or '}' was expected after an object member");
            return false;
        }
    }

    bool parseArray(Value& out) {
        if (++depth_ > kMaxDepth) {
            --depth_;
            fail("the JSON value nests too deeply");
            return false;
        }
        ++pos_;  // '['
        skipWhitespace();
        if (peek() == ']') {
            ++pos_;
            --depth_;
            out = Value(bronze_create_array(0));
            return true;
        }
        ArrayHeader* fresh = ArrayHeader::create(rtHeap(), 4);
        fresh->reserved |= ArrayHeader::kElementsAreNumbers;
        fresh->syncElementsKind();
        Rooted<Value> arr{Value::fromObject(fresh)};
        uint32_t idx = 0;
        for (;;) {
            skipWhitespace();
            Value elem;
            if (!parseValue(elem)) {
                --depth_;
                return false;
            }
            arr.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx++, elem);
            skipWhitespace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                --depth_;
                out = arr.get();
                return true;
            }
            --depth_;
            fail("',' or ']' was expected after an array element");
            return false;
        }
    }

    bool parseValue(Value& out) {
        if (atEnd()) {
            fail("a value was expected");
            return false;
        }
        const CharT c = peek();
        switch (c) {
            case '{': return parseObject(out);
            case '[': return parseArray(out);
            case '"': {
                bool escaped = false;
                size_t start = 0;
                size_t len = 0;
                bool anyWide = false;
                if (!scanString(escaped, start, len, anyWide)) return false;
                out = escaped ? makeStringFromScratch(anyWide)
                              : makeStringFromSpan(data_ + start, len, anyWide);
                return true;
            }
            case 't':
                if (!matchWord("true", 4)) return unexpected();
                out = Value::fromBool(true);
                return true;
            case 'f':
                if (!matchWord("false", 5)) return unexpected();
                out = Value::fromBool(false);
                return true;
            case 'n':
                if (!matchWord("null", 4)) return unexpected();
                out = Value::fromNull();
                return true;
            default: break;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(out);
        return unexpected();
    }
};

// 25.5.1.1 InternalizeJSONProperty: the reviver is called BOTTOM-UP, so a
// nested object has already been rewritten by the time its parent sees it,
// and a reviver that returns `undefined` DELETES the property rather than
// setting it to undefined.
Value internalize(Rooted<Value>& holder, Rooted<Value>& key, Rooted<Value>& reviver);

void internalizeChildren(Rooted<Value>& value, Rooted<Value>& reviver) {
    const bool isArray =
        value.get().isObject() &&
        value.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array;
    if (isArray) {
        const uint32_t length = value.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < length; ++i) {
            Rooted<Value> key{rtMakeString(std::to_string(i))};
            Rooted<Value> replaced{internalize(value, key, reviver)};
            if (replaced.get().isUndefined()) {
                bronze_elem_delete(value.get().rawBits(), key.get().rawBits(), /*strict=*/false);
            } else {
                bronze_elem_set(value.get().rawBits(), key.get().rawBits(),
                                replaced.get().rawBits(), /*strict=*/false);
            }
        }
        return;
    }
    Rooted<Value> keyArray{Value(bronze_object_keys(value.get().rawBits()))};
    const uint32_t count = keyArray.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> key{keyArray.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> replaced{internalize(value, key, reviver)};
        if (replaced.get().isUndefined()) {
            bronze_elem_delete(value.get().rawBits(), key.get().rawBits(), /*strict=*/false);
        } else {
            bronze_elem_set(value.get().rawBits(), key.get().rawBits(), replaced.get().rawBits(), /*strict=*/false);
        }
    }
}

Value internalize(Rooted<Value>& holder, Rooted<Value>& key, Rooted<Value>& reviver) {
    Rooted<Value> value{Value(bronze_elem_get(holder.get().rawBits(), key.get().rawBits()))};
    if (value.get().isObject()) {
        const uint16_t flags = value.get().asObject<HeapObjectHeader>()->flags;
        if (flags == HeapKind::Array || flags == BRONZE_ABI_OBJ_FLAGS_PLAIN) {
            internalizeChildren(value, reviver);
        }
    }
    uint64_t args[2] = {key.get().rawBits(), value.get().rawBits()};
    return Value(bronze_dynamic_call(reviver.get().rawBits(), holder.get().rawBits(), 2, args));
}

Value parseStringHeaderDirect(const Rooted<Value>& text, std::string& error, bool& ok) {
    const StringHeader* hdr = text.get().asString<StringHeader>();
    const uint32_t len = hdr->getLength();
    Value parsed;
    if (hdr->isLatin1()) {
        uint8_t stackBuf[4096];
        std::vector<uint8_t> heapBuf;
        uint8_t* copy = stackBuf;
        if (len > sizeof(stackBuf)) {
            heapBuf.resize(len);
            copy = heapBuf.data();
        }
        if (len > 0) std::memcpy(copy, hdr->latin1Data(), len);
        DirectJsonParser<uint8_t> parser(copy, len, error);
        ok = parser.parseText(parsed);
    } else {
        std::vector<uint16_t> copy(len);
        if (len > 0) std::memcpy(copy.data(), hdr->utf16Data(), static_cast<size_t>(len) * 2);
        DirectJsonParser<uint16_t> parser(copy.data(), len, error);
        ok = parser.parseText(parsed);
    }
    return parsed;
}

uint64_t jsonParse(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> text{rtValueToString(args[0])};
    std::string error;
    bool ok = false;
    Value parsed = parseStringHeaderDirect(text, error, ok);
    if (!ok) {
        if (error.empty()) error = "Unexpected end of JSON input";
        return rtThrowError(ErrorKind::Error, "SyntaxError: " + error).rawBits();
    }

    Rooted<Value> result{parsed};
    Rooted<Value> reviver{args[1]};
    if (!isCallable(reviver.get())) return result.get().rawBits();

    // 25.5.1 step 7: the reviver walk starts from a wrapper holding the whole
    // document under the empty key, so the root itself can be replaced.
    Rooted<Value> wrapper{Value(bronze_create_object())};
    Rooted<Value> emptyKey{rtMakeString("")};
    bronze_elem_set(wrapper.get().rawBits(), emptyKey.get().rawBits(), result.get().rawBits(), /*strict=*/false);
    return internalize(wrapper, emptyKey, reviver).rawBits();
}

uint64_t jsonStringify(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    return rtJsonStringify(args[0], args[1], args[2]).rawBits();
}

uint64_t jsonRawJSON(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (args[0].isUndefined()) {
        return rtThrowError(ErrorKind::SyntaxError, "JSON.rawJSON: undefined is not valid JSON").rawBits();
    }
    Rooted<Value> text{rtValueToString(args[0])};
    const std::vector<uint16_t> units = rtStringUnits(text.get().asString<StringHeader>());
    json::Units source(units.begin(), units.end());

    std::string error;
    json::ValuePtr tree = json::parse(source, error);
    if (!tree) {
        return rtThrowError(ErrorKind::SyntaxError, "SyntaxError: " + error).rawBits();
    }

    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtRootShapeForPrototype(Value::fromNull())))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;

    Rooted<Value> key{rtMakeString("rawJSON")};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, text, nullptr,
                                                /*enumerable=*/true, /*defineOwn=*/true,
                                                /*receiver=*/nullptr, /*refused=*/nullptr,
                                                /*writable=*/false, /*configurable=*/false);

    Rooted<Value> tagKey{rtMakeString("__isRawJSON__")};
    Rooted<Value> tagVal{Value::fromBool(true)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), tagKey, tagVal, nullptr,
                                                /*enumerable=*/false, /*defineOwn=*/true,
                                                /*receiver=*/nullptr, /*refused=*/nullptr,
                                                /*writable=*/false, /*configurable=*/false);

    return obj.get().rawBits();
}

uint64_t jsonIsRawJSON(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> val{args[0]};
    if (!val.get().isObject()) return Value::fromBool(false).rawBits();
    auto* hdr = val.get().asObject<HeapObjectHeader>();
    if (hdr->flags != HeapKind::Plain) return Value::fromBool(false).rawBits();

    Rooted<Value> tagKey{rtMakeString("__isRawJSON__")};
    auto* obj = val.get().asObject<ObjectHeader>();
    if (!obj->shape) return Value::fromBool(false).rawBits();
    Value proto = obj->shape->prototypeValue();
    if (!proto.isNull()) return Value::fromBool(false).rawBits();

    PropertyInfo info;
    if (!obj->shape->lookupProperty(PropertyKey::forString(tagKey.get().asString<StringHeader>()), info)) {
        return Value::fromBool(false).rawBits();
    }
    return Value::fromBool(true).rawBits();
}

using NamespaceFn = NativeMethod;

const NamespaceFn kJsonFunctions[] = {
    {"parse", jsonParse, 2, 2},
    {"stringify", jsonStringify, 3, 3},
    {"rawJSON", jsonRawJSON, 1, 1},
    {"isRawJSON", jsonIsRawJSON, 1, 1},
};

const char* const kJsonUnimplemented[] = {nullptr};

thread_local Value g_jsonNamespace = Value::fromUndefined();

}  // namespace

Value rtJsonNamespace() {
    if (g_jsonNamespace.isObject()) return g_jsonNamespace;
    // 25.5 gives `JSON` the ordinary-object [[Prototype]], %Object.prototype%,
    // and naming it here is what lets a program reflect over the namespace the
    // way it reflects over any object — `Object.getPrototypeOf(JSON)`,
    // `JSON.hasOwnProperty('parse')`. A root shape carrying `undefined` had no
    // answer for either.
    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(rtObjectPrototype())))};
    obj.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
    for (const NamespaceFn& fn : kJsonFunctions) {
        Rooted<Value> key{rtMakeString(fn.name)};
        Rooted<Value> val{rtNativeFunction(fn.code, fn.arity, fn.name, fn.length)};
        // 25.5: `parse` and `stringify` are non-enumerable, like every
        // namespace member — an ordinary assignment's `enumerable: true` put
        // both in `Object.keys(JSON)`.
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true);
        if (std::strcmp(fn.name, "parse") == 0) {
            rtRegisterReplaceableBuiltin(obj.get(), "parse", ReplaceableBuiltin::JsonParse,
                                         val.get());
        }
    }
    // 25.5.3: `JSON[@@toStringTag]` is the string "JSON", an own property of
    // this object — the same arrangement `Math` has, and the reason
    // `Object.prototype.toString.call(JSON)` reads "[object JSON]".
    rtDefineToStringTag(obj, "JSON");
    g_jsonNamespace = obj.get();
    rtHeap().add_permanent_root(&g_jsonNamespace);
    return g_jsonNamespace;
}

bool rtJsonCheckMissingMember(Value obj, const std::string& key) {
    if (!g_jsonNamespace.isObject() || obj.rawBits() != g_jsonNamespace.rawBits()) return false;
    rtCheckUnimplementedMember("JSON", kJsonUnimplemented, sizeof(kJsonUnimplemented) / sizeof(const char*), key);
    return true;
}

Value rtJsonParse(std::string_view utf8) {
    Rooted<Value> text{rtMakeString(utf8)};
    std::string error;
    bool ok = false;
    Value parsed = parseStringHeaderDirect(text, error, ok);
    if (!ok) {
        if (error.empty()) error = "Unexpected end of JSON input";
        return rtThrowError(ErrorKind::Error, "SyntaxError: " + error);
    }
    return parsed;
}

}  // namespace bronze::runtime
