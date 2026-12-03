#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandHeaders = 9007199254740936.0;

namespace HeadersSlot {
// Pairs is a flat Array [lowerName0, value0, lowerName1, value1, ...].
enum : uint32_t { Brand, Pairs, kCount };
}

inline Value getSlot(Rooted<Value>& o, uint32_t s) noexcept {
    return o.get().asObject<ObjectHeader>()->internalSlot(s);
}
inline void setSlot(Rooted<Value>& o, uint32_t s, Value v) noexcept {
    o.get().asObject<ObjectHeader>()->setInternalSlot(s, v);
}

bool isHeaders(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == HeadersSlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandHeaders).rawBits();
}

std::string toStdStr(Value v) {
    Rooted<Value> s{rtValueToString(v)};
    return rtUtf8Chars(s.get().asString<StringHeader>());
}

bool isHttpTokenChar(unsigned char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
        case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
            return true;
        default:
            return false;
    }
}

std::string normalizeHeaderName(const std::string& raw) {
    if (raw.empty()) rtThrowTypeError("Headers: invalid header name");
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (!isHttpTokenChar(c)) rtThrowTypeError("Headers: invalid header name");
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + ('a' - 'A'));
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string normalizeHeaderValue(const std::string& raw) {
    for (unsigned char c : raw) {
        if (c == 0 || c == '\r' || c == '\n') rtThrowTypeError("Headers: invalid header value");
    }
    size_t a = 0;
    size_t b = raw.size();
    while (a < b && (raw[a] == ' ' || raw[a] == '\t')) ++a;
    while (b > a && (raw[b - 1] == ' ' || raw[b - 1] == '\t')) --b;
    return raw.substr(a, b - a);
}

void headersAppendPair(Rooted<Value>& self, const std::string& rawName, const std::string& rawVal) {
    const std::string name = normalizeHeaderName(rawName);
    const std::string val = normalizeHeaderValue(rawVal);
    Rooted<Value> pairs{getSlot(self, HeadersSlot::Pairs)};
    Rooted<Value> k{rtMakeString(name)};
    Rooted<Value> v{rtMakeString(val)};
    const uint32_t idx = pairs.get().asObject<ArrayHeader>()->length;
    pairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, k);
    pairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx + 1, v);
}

// Fetch spec combined sorted entries (set-cookie kept as separate entries).
std::vector<std::pair<std::string, std::string>> headersCanonicalEntries(Rooted<Value>& self) {
    const auto* arr = getSlot(self, HeadersSlot::Pairs).asObject<ArrayHeader>();
    std::vector<std::pair<std::string, std::string>> regular;
    std::vector<std::string> setCookies;
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        std::string k = rtUtf8Chars(arr->getElem(i).asString<StringHeader>());
        std::string v = rtUtf8Chars(arr->getElem(i + 1).asString<StringHeader>());
        if (k == "set-cookie") {
            setCookies.push_back(std::move(v));
        } else {
            bool merged = false;
            for (auto& p : regular) {
                if (p.first == k) {
                    p.second += ", ";
                    p.second += v;
                    merged = true;
                    break;
                }
            }
            if (!merged) regular.emplace_back(std::move(k), std::move(v));
        }
    }
    for (auto& sc : setCookies) regular.emplace_back("set-cookie", std::move(sc));
    std::stable_sort(regular.begin(), regular.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    return regular;
}

Value createEmptyHeaders() {
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(),
        webBuiltins().headersCtor.asObject<FunctionHeader>()->instance_shape, HeadersSlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> pairs{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    setSlot(self, HeadersSlot::Brand, Value::fromDouble(kBrandHeaders));
    setSlot(self, HeadersSlot::Pairs, pairs.get());
    return self.get();
}

void fillHeadersFromInit(Rooted<Value>& self, Rooted<Value>& init) {
    if (init.get().isUndefined() || init.get().isNull()) return;
    if (isHeaders(init.get())) {
        Rooted<Value> src{getSlot(init, HeadersSlot::Pairs)};
        const uint32_t len = src.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i + 1 < len; i += 2) {
            const std::string k =
                rtUtf8Chars(src.get().asObject<ArrayHeader>()->getElem(i).asString<StringHeader>());
            const std::string v =
                rtUtf8Chars(src.get().asObject<ArrayHeader>()->getElem(i + 1).asString<StringHeader>());
            headersAppendPair(self, k, v);
        }
        return;
    }
    if (!init.get().isObject()) {
        rtThrowTypeError("Headers init must be an object or iterable");
    }
    Rooted<Value> symIt{Value::fromSymbol(rtSymbolIterator())};
    Rooted<Value> iterMethod{Value(bronze_elem_get(init.get().rawBits(), symIt.get().rawBits()))};
    if (rtIsCallableValue(iterMethod.get())) {
        Rooted<Value> rec{Value(bronze_iter_open(init.get().rawBits()))};
        rtCloseIteratorOnThrow(rec, [&] {
            while (bronze_iter_step(rec.get().rawBits())) {
                Rooted<Value> entry{Value(bronze_iter_value(rec.get().rawBits()))};
                if (!entry.get().isObject()) {
                    rtThrowTypeError("Headers sequence item must be iterable");
                }
                Rooted<Value> inner{Value(bronze_iter_open(entry.get().rawBits()))};
                std::vector<std::string> kv;
                rtCloseIteratorOnThrow(inner, [&] {
                    while (bronze_iter_step(inner.get().rawBits())) {
                        kv.push_back(toStdStr(Value(bronze_iter_value(inner.get().rawBits()))));
                    }
                });
                if (kv.size() != 2) {
                    rtThrowTypeError("Headers pair must have exactly 2 elements");
                }
                headersAppendPair(self, kv[0], kv[1]);
            }
        });
        return;
    }
    Rooted<Value> keysArr{Value(bronze_object_keys(init.get().rawBits()))};
    const uint32_t klen = keysArr.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i < klen; ++i) {
        Rooted<Value> k{keysArr.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{Value(bronze_elem_get(init.get().rawBits(), k.get().rawBits()))};
        headersAppendPair(self, toStdStr(k.get()), toStdStr(v.get()));
    }
}

uint64_t headersCtorImpl(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> self{createEmptyHeaders()};
    if (argc >= 1 && !args[0].isUndefined()) {
        Rooted<Value> init{args[0]};
        fillHeadersFromInit(self, init);
    }
    return self.get().rawBits();
}

uint64_t headersAppend(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("Headers.append requires 2 arguments").rawBits();
    headersAppendPair(self, toStdStr(args[0]), toStdStr(args[1]));
    return Value::fromUndefined().rawBits();
}

uint64_t headersDelete(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Headers.delete requires 1 argument").rawBits();
    const std::string name = normalizeHeaderName(toStdStr(args[0]));
    Rooted<Value> oldPairs{getSlot(self, HeadersSlot::Pairs)};
    Rooted<Value> newPairs{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    const uint32_t len = oldPairs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{oldPairs.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{oldPairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == name) continue;
        const uint32_t dst = newPairs.get().asObject<ArrayHeader>()->length;
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
    }
    setSlot(self, HeadersSlot::Pairs, newPairs.get());
    return Value::fromUndefined().rawBits();
}

uint64_t headersGet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Headers.get requires 1 argument").rawBits();
    const std::string name = normalizeHeaderName(toStdStr(args[0]));
    const auto* arr = getSlot(self, HeadersSlot::Pairs).asObject<ArrayHeader>();
    std::string combined;
    bool found = false;
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (rtUtf8Chars(arr->getElem(i).asString<StringHeader>()) == name) {
            if (found) combined += ", ";
            combined += rtUtf8Chars(arr->getElem(i + 1).asString<StringHeader>());
            found = true;
        }
    }
    return found ? rtMakeString(combined).rawBits() : Value::fromNull().rawBits();
}

uint64_t headersGetSetCookie(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    Rooted<Value> pairs{getSlot(self, HeadersSlot::Pairs)};
    Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
    const uint32_t len = pairs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{pairs.get().asObject<ArrayHeader>()->getElem(i)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == "set-cookie") {
            Rooted<Value> v{pairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
            const uint32_t dst = out.get().asObject<ArrayHeader>()->length;
            out.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, v);
        }
    }
    return out.get().rawBits();
}

uint64_t headersHas(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Headers.has requires 1 argument").rawBits();
    const std::string name = normalizeHeaderName(toStdStr(args[0]));
    const auto* arr = getSlot(self, HeadersSlot::Pairs).asObject<ArrayHeader>();
    for (uint32_t i = 0; i + 1 < arr->length; i += 2) {
        if (rtUtf8Chars(arr->getElem(i).asString<StringHeader>()) == name) {
            return Value::fromBool(true).rawBits();
        }
    }
    return Value::fromBool(false).rawBits();
}

uint64_t headersSet(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 2) return rtThrowTypeError("Headers.set requires 2 arguments").rawBits();
    const std::string name = normalizeHeaderName(toStdStr(args[0]));
    const std::string val = normalizeHeaderValue(toStdStr(args[1]));
    Rooted<Value> oldPairs{getSlot(self, HeadersSlot::Pairs)};
    Rooted<Value> newPairs{Value::fromObject(ArrayHeader::create(rtHeap(), 8))};
    bool replaced = false;
    const uint32_t len = oldPairs.get().asObject<ArrayHeader>()->length;
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        Rooted<Value> k{oldPairs.get().asObject<ArrayHeader>()->getElem(i)};
        Rooted<Value> v{oldPairs.get().asObject<ArrayHeader>()->getElem(i + 1)};
        if (rtUtf8Chars(k.get().asString<StringHeader>()) == name) {
            if (!replaced) {
                Rooted<Value> nk{rtMakeString(name)};
                Rooted<Value> nv{rtMakeString(val)};
                const uint32_t dst = newPairs.get().asObject<ArrayHeader>()->length;
                newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, nk);
                newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, nv);
                replaced = true;
            }
            continue;
        }
        const uint32_t dst = newPairs.get().asObject<ArrayHeader>()->length;
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, k);
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, v);
    }
    if (!replaced) {
        Rooted<Value> nk{rtMakeString(name)};
        Rooted<Value> nv{rtMakeString(val)};
        const uint32_t dst = newPairs.get().asObject<ArrayHeader>()->length;
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, nk);
        newPairs.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst + 1, nv);
    }
    setSlot(self, HeadersSlot::Pairs, newPairs.get());
    return Value::fromUndefined().rawBits();
}

uint64_t headersForEach(uint64_t, uint64_t t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(t)};
    if (!isHeaders(self.get())) return rtThrowTypeError("Illegal invocation").rawBits();
    RootedArgs args{argc, argv};
    if (argc < 1 || !rtIsCallableValue(args[0])) {
        return rtThrowTypeError("Headers.forEach callback must be callable").rawBits();
    }
    Rooted<Value> cb{args[0]};
    Rooted<Value> thisArg{argc >= 2 ? args[1] : Value::fromUndefined()};
    auto entries = headersCanonicalEntries(self);
    for (const auto& [k, v] : entries) {
        RootedBlock callArgs(3);
        callArgs.set(0, rtMakeString(v));
        callArgs.set(1, rtMakeString(k));
        callArgs.set(2, self.get());
        bronze_dynamic_call(cb.get().rawBits(), thisArg.get().rawBits(), 3, callArgs.data());
    }
    return Value::fromUndefined().rawBits();
}

Value headersMakeIter(Rooted<Value>& self, int mode) {
    auto entries = headersCanonicalEntries(self);
    Rooted<Value> items{
        Value::fromObject(ArrayHeader::create(rtHeap(), static_cast<uint32_t>(entries.size())))};
    for (const auto& [k, v] : entries) {
        const uint32_t dst = items.get().asObject<ArrayHeader>()->length;
        if (mode == 0) {
            Rooted<Value> ks{rtMakeString(k)};
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, ks);
        } else if (mode == 1) {
            Rooted<Value> vs{rtMakeString(v)};
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, vs);
        } else {
            Rooted<Value> pair{Value::fromObject(ArrayHeader::create(rtHeap(), 2))};
            Rooted<Value> ks{rtMakeString(k)};
            Rooted<Value> vs{rtMakeString(v)};
            pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 0, ks);
            pair.get().asObject<ArrayHeader>()->setElem(rtHeap(), 1, vs);
            items.get().asObject<ArrayHeader>()->setElem(rtHeap(), dst, pair);
        }
    }
    return makeWebArrayIterator(items);
}

uint64_t headersKeys(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isHeaders(s.get()) ? headersMakeIter(s, 0).rawBits()
                              : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t headersValues(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isHeaders(s.get()) ? headersMakeIter(s, 1).rawBits()
                              : rtThrowTypeError("Illegal invocation").rawBits();
}
uint64_t headersEntries(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return isHeaders(s.get()) ? headersMakeIter(s, 2).rawBits()
                              : rtThrowTypeError("Illegal invocation").rawBits();
}

// ---- Web Crypto (`crypto.getRandomValues`, `crypto.randomUUID`, `Crypto`) ---

constexpr double kBrandCrypto = 9007199254740947.0;

bool isCryptoInstance(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == 1 &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandCrypto).rawBits();
}

uint64_t cryptoCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("Illegal constructor").rawBits();
}

uint64_t cryptoGetSubtle(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    if (!isCryptoInstance(Value(thisBits))) {
        return rtThrowTypeError("Crypto.prototype.subtle: incompatible receiver").rawBits();
    }
    return webBuiltins().subtleCryptoObj.rawBits();
}

bool isIntegerTypedArrayKind(ElementKind kind) {
    switch (kind) {
        case ElementKind::Int8:
        case ElementKind::Uint8:
        case ElementKind::Uint8Clamped:
        case ElementKind::Int16:
        case ElementKind::Uint16:
        case ElementKind::Int32:
        case ElementKind::Uint32:
        case ElementKind::BigInt64:
        case ElementKind::BigUint64:
            return true;
        default:
            return false;
    }
}

uint64_t cryptoGetRandomValues(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1 || !args[0].isObject() ||
        args[0].asObject<HeapObjectHeader>()->flags != TypedArrayHeader::kFlags) {
        return rtThrowTypeError("crypto.getRandomValues requires an integer TypedArray").rawBits();
    }
    auto* ta = args[0].asObject<TypedArrayHeader>();
    if (!isIntegerTypedArrayKind(ta->elementKind())) {
        Rooted<Value> err{makeDomException(
            "The provided ArrayBufferView is not an integer TypedArray", "TypeMismatchError")};
        rtThrow(err.get());
        return Value::fromUndefined().rawBits();
    }
    if (ta->isOutOfBounds()) {
        return rtThrowTypeError("crypto.getRandomValues: detached or out-of-bounds TypedArray")
            .rawBits();
    }
    const uint32_t bl = ta->byteLength();
    if (bl > 65536u) {
        Rooted<Value> err{makeDomException(
            "The ArrayBufferView's byte length exceeds the maximum allowed (65536)",
            "QuotaExceededError")};
        rtThrow(err.get());
        return Value::fromUndefined().rawBits();
    }
    if (!fillCsprngBytes(ta->bytes(), bl)) {
        return rtThrowError(ErrorKind::Error, "crypto.getRandomValues failed to read OS entropy")
            .rawBits();
    }
    return args[0].rawBits();
}

uint64_t cryptoRandomUUID(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    uint8_t b[16];
    if (!fillCsprngBytes(b, sizeof(b))) {
        return rtThrowError(ErrorKind::Error, "crypto.randomUUID failed to read OS entropy")
            .rawBits();
    }
    b[6] = static_cast<uint8_t>((b[6] & 0x0Fu) | 0x40u);  // version 4
    b[8] = static_cast<uint8_t>((b[8] & 0x3Fu) | 0x80u);  // variant RFC 4122
    char buf[37];
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0],
                  b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13],
                  b[14], b[15]);
    return rtMakeString(std::string_view(buf, 36)).rawBits();
}

}  // namespace

bool fillCsprngBytes(uint8_t* dst, size_t len) {
    if (len == 0) return true;
#if defined(_WIN32)
    return BCryptGenRandom(nullptr, dst, static_cast<ULONG>(len),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    size_t done = 0;
#if defined(__linux__)
    while (done < len) {
        ssize_t n = getrandom(dst + done, len - done, 0);
        if (n > 0) {
            done += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (done == len) return true;
#endif
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    while (done < len) {
        ssize_t n = read(fd, dst + done, len - done);
        if (n > 0) done += static_cast<size_t>(n);
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    close(fd);
    return done == len;
#endif
}

Value createHeadersFromInit(Value initVal) {
    Rooted<Value> init{initVal};
    Rooted<Value> h{createEmptyHeaders()};
    if (!init.get().isUndefined()) fillHeadersFromInit(h, init);
    return h.get();
}

void initCryptoAndHeadersBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("Headers", webSubclassable<headersCtorImpl, &WebBuiltins::headersCtor>, 0,
                  w.headersCtor, w.headersProto);
    {
        Rooted<Value> proto{w.headersProto};
        setProtoMethod(proto, "append", headersAppend, 2, 2);
        setProtoMethod(proto, "delete", headersDelete, 1, 1);
        setProtoMethod(proto, "get", headersGet, 1, 1);
        setProtoMethod(proto, "getSetCookie", headersGetSetCookie, 0, 0);
        setProtoMethod(proto, "has", headersHas, 1, 1);
        setProtoMethod(proto, "set", headersSet, 2, 2);
        setProtoMethod(proto, "forEach", headersForEach, 2, 1);
        setProtoMethod(proto, "keys", headersKeys, 0, 0);
        setProtoMethod(proto, "values", headersValues, 0, 0);
        setProtoMethod(proto, "entries", headersEntries, 0, 0);
        setProtoSymbolMethod(proto, Value::fromSymbol(rtSymbolIterator()), headersEntries, 0,
                             "entries", 0);
        w.headersProto = proto.get();
    }

    buildWebClass("Crypto", cryptoCtorImpl, 0, w.cryptoCtor, w.cryptoProto);
    {
        Rooted<Value> proto{w.cryptoProto};
        setProtoGetter(proto, "subtle", cryptoGetSubtle);
        setProtoMethod(proto, "getRandomValues", cryptoGetRandomValues, 1, 1);
        setProtoMethod(proto, "randomUUID", cryptoRandomUUID, 0, 0);
        w.cryptoProto = proto.get();
    }
    ObjectHeader* cryptoHdr = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(w.cryptoProto), 1);
    cryptoHdr->header.flags = HeapKind::Plain;
    cryptoHdr->setInternalSlot(0, Value::fromDouble(kBrandCrypto));
    w.cryptoObj = Value::fromObject(cryptoHdr);
}

}  // namespace bronze::runtime::web_detail
