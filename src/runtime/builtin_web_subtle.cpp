#include "runtime/builtin_web_internal.h"
#include "runtime/web_crypto_primitives.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandSubtleCrypto = 9007199254740948.0;
constexpr double kBrandCryptoKey = 9007199254740949.0;

namespace KeySlot {
enum : uint32_t { Brand, Type, Extractable, Algorithm, Usages, RawBytes, kCount };
}

bool isSubtle(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == 1 &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandSubtleCrypto).rawBits();
}

bool isCryptoKey(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* o = v.asObject<ObjectHeader>();
    return o->internalSlotCount() == KeySlot::kCount &&
           o->internalSlot(0).rawBits() == Value::fromDouble(kBrandCryptoKey).rawBits();
}

Value rejectTypeError(const char* msg) {
    Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError, msg)};
    Rooted<Value> p{rtNewPromise()};
    rtRejectPromise(p, err);
    return p.get();
}

Value rejectDom(const char* msg, const char* domName) {
    Rooted<Value> err{makeDomException(msg, domName)};
    Rooted<Value> p{rtNewPromise()};
    rtRejectPromise(p, err);
    return p.get();
}

std::string toUpperAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    }
    return s;
}

bool extractAlgName(Value algVal, std::string& upperOut) {
    if (algVal.isString()) {
        upperOut = toUpperAscii(rtUtf8Chars(algVal.asString<StringHeader>()));
        return true;
    }
    if (algVal.isObject()) {
        Rooted<Value> obj{algVal};
        Rooted<Value> nk{rtMakeString("name")};
        Rooted<Value> nv{Value(bronze_elem_get(obj.get().rawBits(), nk.get().rawBits()))};
        if (nv.get().isUndefined()) return false;
        Rooted<Value> ns{rtValueToString(nv.get())};
        upperOut = toUpperAscii(rtUtf8Chars(ns.get().asString<StringHeader>()));
        return true;
    }
    return false;
}

bool parseHashAlg(Value v, CryptoHashAlg& algOut, const char*& canonName) {
    std::string up;
    if (!extractAlgName(v, up)) return false;
    if (up == "SHA-1") {
        algOut = CryptoHashAlg::Sha1;
        canonName = "SHA-1";
        return true;
    }
    if (up == "SHA-256") {
        algOut = CryptoHashAlg::Sha256;
        canonName = "SHA-256";
        return true;
    }
    if (up == "SHA-384") {
        algOut = CryptoHashAlg::Sha384;
        canonName = "SHA-384";
        return true;
    }
    if (up == "SHA-512") {
        algOut = CryptoHashAlg::Sha512;
        canonName = "SHA-512";
        return true;
    }
    return false;
}

std::string base64UrlEncode(const uint8_t* data, size_t len) {
    static constexpr char kTab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const bool has1 = (i + 1 < len);
        const bool has2 = (i + 2 < len);
        const uint32_t b1 = has1 ? data[i + 1] : 0;
        const uint32_t b2 = has2 ? data[i + 2] : 0;
        out.push_back(kTab[(b0 >> 2) & 0x3Fu]);
        out.push_back(kTab[((b0 & 0x03u) << 4) | ((b1 >> 4) & 0x0Fu)]);
        if (has1) out.push_back(kTab[((b1 & 0x0Fu) << 2) | ((b2 >> 6) & 0x03u)]);
        if (has2) out.push_back(kTab[b2 & 0x3Fu]);
    }
    return out;
}

bool base64UrlDecode(std::string_view s, std::vector<uint8_t>& out) {
    out.clear();
    uint32_t buf = 0;
    int bits = 0;
    for (char ch : s) {
        if (ch == '=') continue;
        int v = -1;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = 26 + (ch - 'a');
        else if (ch >= '0' && ch <= '9') v = 52 + (ch - '0');
        else if (ch == '-' || ch == '+') v = 62;
        else if (ch == '_' || ch == '/') v = 63;
        else return false;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buf >> bits) & 0xFFu));
        }
    }
    return true;
}

bool readUsagesList(Value usagesVal, std::vector<std::string>& out) {
    out.clear();
    Rooted<Value> uv{usagesVal};
    Rooted<Value> rec{rtOpenIterator(uv.get())};
    rtCloseIteratorOnThrow(rec, [&] {
        while (bronze_iter_step(rec.get().rawBits())) {
            Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
            Rooted<Value> s{rtValueToString(item.get())};
            std::string u = rtUtf8Chars(s.get().asString<StringHeader>());
            if (std::find(out.begin(), out.end(), u) == out.end()) out.push_back(std::move(u));
        }
    });
    return true;
}

bool usagesAllowed(const std::vector<std::string>& usages, const char* const* allowed,
                   size_t allowedCount) {
    if (usages.empty()) return false;
    for (const auto& u : usages) {
        bool ok = false;
        for (size_t i = 0; i < allowedCount; ++i) {
            if (u == allowed[i]) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }
    return true;
}

bool keyHasUsage(Rooted<Value>& key, const char* usage) {
    Rooted<Value> arr{key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Usages)};
    const auto* a = arr.get().asObject<ArrayHeader>();
    for (uint32_t i = 0; i < a->length; ++i) {
        Value el = a->getElem(i);
        if (el.isString() && rtUtf8Chars(el.asString<StringHeader>()) == usage) return true;
    }
    return false;
}

std::string keyAlgName(Rooted<Value>& key) {
    Rooted<Value> alg{key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Algorithm)};
    std::string up;
    extractAlgName(alg.get(), up);
    return up;
}

bool readKeyRawBytes(Rooted<Value>& key, std::vector<uint8_t>& out) {
    Value buf = key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::RawBytes);
    return appendBufferSource(buf, out);
}

Value makeCryptoKeyObj(bool extractable, Rooted<Value>& algObj,
                       const std::vector<std::string>& usages, const uint8_t* raw, size_t rawLen) {
    ObjectHeader* inst = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(webBuiltins().cryptoKeyProto), KeySlot::kCount);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> key{Value::fromObject(inst)};
    Rooted<Value> typeStr{rtMakeString("secret")};
    Rooted<Value> usagesArr{
        Value::fromObject(ArrayHeader::create(rtHeap(), static_cast<uint32_t>(usages.size())))};
    for (uint32_t i = 0; i < usages.size(); ++i) {
        Rooted<Value> s{rtMakeString(usages[i])};
        usagesArr.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, s);
    }
    Rooted<Value> rawBuf{makeArrayBuffer(raw, rawLen)};
    key.get().asObject<ObjectHeader>()->setInternalSlot(KeySlot::Brand,
                                                        Value::fromDouble(kBrandCryptoKey));
    key.get().asObject<ObjectHeader>()->setInternalSlot(KeySlot::Type, typeStr.get());
    key.get().asObject<ObjectHeader>()->setInternalSlot(KeySlot::Extractable,
                                                        Value::fromBool(extractable));
    key.get().asObject<ObjectHeader>()->setInternalSlot(KeySlot::Algorithm, algObj.get());
    key.get().asObject<ObjectHeader>()->setInternalSlot(KeySlot::Usages, usagesArr.get());
    key.get().asObject<ObjectHeader>()->setInternalSlot(KeySlot::RawBytes, rawBuf.get());
    return key.get();
}

Value makeHmacKeyAlgObj(const char* hashName, size_t bitLen) {
    Rooted<Value> hashObj{Value(bronze_create_object())};
    Rooted<Value> hn{rtMakeString(hashName)};
    setOwnProp(hashObj, "name", hn, /*enumerable=*/true);
    Rooted<Value> alg{Value(bronze_create_object())};
    Rooted<Value> nm{rtMakeString("HMAC")};
    Rooted<Value> lenVal{Value::fromDouble(static_cast<double>(bitLen))};
    setOwnProp(alg, "name", nm, /*enumerable=*/true);
    setOwnProp(alg, "hash", hashObj, /*enumerable=*/true);
    setOwnProp(alg, "length", lenVal, /*enumerable=*/true);
    return alg.get();
}

Value makeAesKeyAlgObj(const char* aesName, size_t bitLen) {
    Rooted<Value> alg{Value(bronze_create_object())};
    Rooted<Value> nm{rtMakeString(aesName)};
    Rooted<Value> lenVal{Value::fromDouble(static_cast<double>(bitLen))};
    setOwnProp(alg, "name", nm, /*enumerable=*/true);
    setOwnProp(alg, "length", lenVal, /*enumerable=*/true);
    return alg.get();
}

const char* jwkAlgForKey(const std::string& algName, Rooted<Value>& keyAlg, size_t byteLen) {
    if (algName == "HMAC") {
        Rooted<Value> hk{rtMakeString("hash")};
        Rooted<Value> hv{Value(bronze_elem_get(keyAlg.get().rawBits(), hk.get().rawBits()))};
        CryptoHashAlg ha = CryptoHashAlg::Sha256;
        const char* hn = nullptr;
        if (parseHashAlg(hv.get(), ha, hn)) {
            switch (ha) {
                case CryptoHashAlg::Sha1: return "HS1";
                case CryptoHashAlg::Sha256: return "HS256";
                case CryptoHashAlg::Sha384: return "HS384";
                case CryptoHashAlg::Sha512: return "HS512";
            }
        }
    } else if (algName == "AES-CBC") {
        if (byteLen == 16) return "A128CBC";
        if (byteLen == 24) return "A192CBC";
        if (byteLen == 32) return "A256CBC";
    } else if (algName == "AES-GCM") {
        if (byteLen == 16) return "A128GCM";
        if (byteLen == 24) return "A192GCM";
        if (byteLen == 32) return "A256GCM";
    }
    return nullptr;
}

// ---- CryptoKey & SubtleCrypto ctors/getters ---------------------------------

uint64_t cryptoKeyCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("Illegal constructor: CryptoKey").rawBits();
}

uint64_t subtleCryptoCtorImpl(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("Illegal constructor: SubtleCrypto").rawBits();
}

uint64_t keyGetType(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isCryptoKey(self)) return rtThrowTypeError("CryptoKey.type: incompatible receiver").rawBits();
    return self.asObject<ObjectHeader>()->internalSlot(KeySlot::Type).rawBits();
}

uint64_t keyGetExtractable(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isCryptoKey(self)) {
        return rtThrowTypeError("CryptoKey.extractable: incompatible receiver").rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(KeySlot::Extractable).rawBits();
}

uint64_t keyGetAlgorithm(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Value self(t);
    if (!isCryptoKey(self)) {
        return rtThrowTypeError("CryptoKey.algorithm: incompatible receiver").rawBits();
    }
    return self.asObject<ObjectHeader>()->internalSlot(KeySlot::Algorithm).rawBits();
}

uint64_t keyGetUsages(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(t)};
    if (!isCryptoKey(self.get())) {
        return rtThrowTypeError("CryptoKey.usages: incompatible receiver").rawBits();
    }
    Rooted<Value> src{self.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Usages)};
    const uint32_t n = src.get().asObject<ArrayHeader>()->length;
    Rooted<Value> copy{Value::fromObject(ArrayHeader::create(rtHeap(), n))};
    for (uint32_t i = 0; i < n; ++i) {
        Rooted<Value> el{src.get().asObject<ArrayHeader>()->getElem(i)};
        copy.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, el);
    }
    return copy.get().rawBits();
}

// ---- SubtleCrypto methods (all async: errors reject the returned Promise) ---

template <typename Fn>
uint64_t runAsyncSubtle(uint64_t thisBits, Fn&& body) {
    if (!isSubtle(Value(thisBits))) {
        return rejectTypeError("SubtleCrypto method called on incompatible receiver").rawBits();
    }
    Value caught;
    Rooted<Value> result{Value::fromUndefined()};
    if (rtTryCatch([&] { result.set(body()); }, caught)) {
        Rooted<Value> err{caught};
        Rooted<Value> p{rtNewPromise()};
        rtRejectPromise(p, err);
        return p.get().rawBits();
    }
    return result.get().rawBits();
}

uint64_t subtleDigest(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 2) return rejectTypeError("SubtleCrypto.digest requires 2 arguments");
        CryptoHashAlg halg = CryptoHashAlg::Sha256;
        const char* canon = nullptr;
        if (!parseHashAlg(args[0], halg, canon)) {
            return rejectDom("Unsupported digest algorithm", "NotSupportedError");
        }
        std::vector<uint8_t> data;
        if (!appendBufferSource(args[1], data)) {
            return rejectTypeError("SubtleCrypto.digest data must be a BufferSource");
        }
        const std::vector<uint8_t> digest = computeHash(halg, data.data(), data.size());
        Rooted<Value> buf{makeArrayBuffer(digest.data(), digest.size())};
        return rtPromiseResolveValue(buf);
    });
}

uint64_t subtleGenerateKey(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 3) return rejectTypeError("SubtleCrypto.generateKey requires 3 arguments");
        std::string algUp;
        if (!extractAlgName(args[0], algUp)) {
            return rejectDom("Invalid algorithm", "NotSupportedError");
        }
        const bool extractable = bronze_truthy(args[1].rawBits()) != 0;
        std::vector<std::string> usages;
        readUsagesList(args[2], usages);
        Rooted<Value> algObj{args[0]};

        if (algUp == "HMAC") {
            static constexpr const char* kHmacUsages[] = {"sign", "verify"};
            if (!usagesAllowed(usages, kHmacUsages, 2)) {
                return rejectDom("Invalid key usages for HMAC", "SyntaxError");
            }
            if (!algObj.get().isObject()) {
                return rejectTypeError("HMAC generateKey requires algorithm object with hash");
            }
            Rooted<Value> hk{rtMakeString("hash")};
            Rooted<Value> hv{Value(bronze_elem_get(algObj.get().rawBits(), hk.get().rawBits()))};
            CryptoHashAlg halg = CryptoHashAlg::Sha256;
            const char* hashName = nullptr;
            if (!parseHashAlg(hv.get(), halg, hashName)) {
                return rejectDom("Unsupported HMAC hash algorithm", "NotSupportedError");
            }
            size_t bitLen = hashBlockSize(halg) * 8;
            Rooted<Value> lk{rtMakeString("length")};
            Rooted<Value> lv{Value(bronze_elem_get(algObj.get().rawBits(), lk.get().rawBits()))};
            if (!lv.get().isUndefined()) {
                const double d = rtToNumber(lv.get());
                if (!std::isfinite(d) || d <= 0.0 || std::floor(d) != d ||
                    d > static_cast<double>(kMaxSubtleBitLength) ||
                    static_cast<size_t>(d) % 8 != 0) {
                    return rejectDom("Invalid HMAC key length", "OperationError");
                }
                bitLen = static_cast<size_t>(d);
            }
            std::vector<uint8_t> raw(bitLen / 8);
            if (!fillCsprngBytes(raw.data(), raw.size())) {
                return rejectDom("CSPRNG failure", "OperationError");
            }
            Rooted<Value> keyAlg{makeHmacKeyAlgObj(hashName, bitLen)};
            Rooted<Value> key{makeCryptoKeyObj(extractable, keyAlg, usages, raw.data(), raw.size())};
            return rtPromiseResolveValue(key);
        }

        if (algUp == "AES-CBC" || algUp == "AES-GCM") {
            static constexpr const char* kAesUsages[] = {"encrypt", "decrypt", "wrapKey",
                                                         "unwrapKey"};
            if (!usagesAllowed(usages, kAesUsages, 4)) {
                return rejectDom("Invalid key usages for AES", "SyntaxError");
            }
            if (!algObj.get().isObject()) {
                return rejectTypeError("AES generateKey requires algorithm object with length");
            }
            Rooted<Value> lk{rtMakeString("length")};
            Rooted<Value> lv{Value(bronze_elem_get(algObj.get().rawBits(), lk.get().rawBits()))};
            const double d = rtToNumber(lv.get());
            if (d != 128.0 && d != 192.0 && d != 256.0) {
                return rejectDom("AES key length must be 128, 192, or 256", "OperationError");
            }
            const size_t bitLen = static_cast<size_t>(d);
            std::vector<uint8_t> raw(bitLen / 8);
            if (!fillCsprngBytes(raw.data(), raw.size())) {
                return rejectDom("CSPRNG failure", "OperationError");
            }
            Rooted<Value> keyAlg{makeAesKeyAlgObj(algUp.c_str(), bitLen)};
            Rooted<Value> key{makeCryptoKeyObj(extractable, keyAlg, usages, raw.data(), raw.size())};
            return rtPromiseResolveValue(key);
        }

        return rejectDom("Unsupported generateKey algorithm", "NotSupportedError");
    });
}

uint64_t subtleImportKey(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 5) return rejectTypeError("SubtleCrypto.importKey requires 5 arguments");
        Rooted<Value> fmtStr{rtValueToString(args[0])};
        const std::string fmt = rtUtf8Chars(fmtStr.get().asString<StringHeader>());
        if (fmt != "raw" && fmt != "jwk") {
            return rejectDom("Unsupported key format", "NotSupportedError");
        }
        std::string algUp;
        if (!extractAlgName(args[2], algUp)) {
            return rejectDom("Unsupported importKey algorithm", "NotSupportedError");
        }
        const bool extractable = bronze_truthy(args[3].rawBits()) != 0;
        std::vector<std::string> usages;
        readUsagesList(args[4], usages);

        std::vector<uint8_t> raw;
        if (fmt == "raw") {
            if (!appendBufferSource(args[1], raw)) {
                return rejectTypeError("importKey raw keyData must be a BufferSource");
            }
        } else {
            if (!args[1].isObject()) {
                return rejectTypeError("importKey jwk keyData must be an object");
            }
            Rooted<Value> jwk{args[1]};
            Rooted<Value> ktyK{rtMakeString("kty")};
            Rooted<Value> ktyV{Value(bronze_elem_get(jwk.get().rawBits(), ktyK.get().rawBits()))};
            if (!ktyV.get().isString() ||
                rtUtf8Chars(ktyV.get().asString<StringHeader>()) != "oct") {
                return rejectDom("JWK kty must be 'oct'", "DataError");
            }
            Rooted<Value> kK{rtMakeString("k")};
            Rooted<Value> kV{Value(bronze_elem_get(jwk.get().rawBits(), kK.get().rawBits()))};
            if (!kV.get().isString() ||
                !base64UrlDecode(rtUtf8Chars(kV.get().asString<StringHeader>()), raw)) {
                return rejectDom("Invalid JWK 'k' field", "DataError");
            }
            Rooted<Value> extK{rtMakeString("ext")};
            Rooted<Value> extV{Value(bronze_elem_get(jwk.get().rawBits(), extK.get().rawBits()))};
            if (!extV.get().isUndefined() && bronze_truthy(extV.get().rawBits()) == 0 &&
                extractable) {
                return rejectDom("JWK ext=false forbids extractable=true", "DataError");
            }
        }

        Rooted<Value> algVal{args[2]};
        if (algUp == "HMAC") {
            static constexpr const char* kHmacUsages[] = {"sign", "verify"};
            if (!usagesAllowed(usages, kHmacUsages, 2)) {
                return rejectDom("Invalid key usages for HMAC", "SyntaxError");
            }
            if (raw.empty()) return rejectDom("HMAC key cannot be empty", "DataError");
            if (!algVal.get().isObject()) {
                return rejectTypeError("HMAC importKey requires algorithm object with hash");
            }
            Rooted<Value> hk{rtMakeString("hash")};
            Rooted<Value> hv{Value(bronze_elem_get(algVal.get().rawBits(), hk.get().rawBits()))};
            CryptoHashAlg halg = CryptoHashAlg::Sha256;
            const char* hashName = nullptr;
            if (!parseHashAlg(hv.get(), halg, hashName)) {
                return rejectDom("Unsupported HMAC hash", "NotSupportedError");
            }
            size_t bitLen = raw.size() * 8;
            Rooted<Value> lk{rtMakeString("length")};
            Rooted<Value> lv{Value(bronze_elem_get(algVal.get().rawBits(), lk.get().rawBits()))};
            if (!lv.get().isUndefined()) {
                const double d = rtToNumber(lv.get());
                if (d != static_cast<double>(bitLen)) {
                    return rejectDom("HMAC length mismatch", "DataError");
                }
            }
            Rooted<Value> keyAlg{makeHmacKeyAlgObj(hashName, bitLen)};
            Rooted<Value> key{makeCryptoKeyObj(extractable, keyAlg, usages, raw.data(), raw.size())};
            return rtPromiseResolveValue(key);
        }

        if (algUp == "AES-CBC" || algUp == "AES-GCM") {
            static constexpr const char* kAesUsages[] = {"encrypt", "decrypt", "wrapKey",
                                                         "unwrapKey"};
            if (!usagesAllowed(usages, kAesUsages, 4)) {
                return rejectDom("Invalid key usages for AES", "SyntaxError");
            }
            if (raw.size() != 16 && raw.size() != 24 && raw.size() != 32) {
                return rejectDom("AES key must be 128, 192, or 256 bits", "DataError");
            }
            Rooted<Value> keyAlg{makeAesKeyAlgObj(algUp.c_str(), raw.size() * 8)};
            Rooted<Value> key{makeCryptoKeyObj(extractable, keyAlg, usages, raw.data(), raw.size())};
            return rtPromiseResolveValue(key);
        }

        if (algUp == "PBKDF2" || algUp == "HKDF") {
            return importSubtleKdfKey(fmt, algUp, extractable, usages, raw);
        }

        return rejectDom("Unsupported importKey algorithm", "NotSupportedError");
    });
}

uint64_t subtleExportKey(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 2) return rejectTypeError("SubtleCrypto.exportKey requires 2 arguments");
        Rooted<Value> fmtStr{rtValueToString(args[0])};
        const std::string fmt = rtUtf8Chars(fmtStr.get().asString<StringHeader>());
        if (fmt != "raw" && fmt != "jwk") {
            return rejectDom("Unsupported export format", "NotSupportedError");
        }
        if (!isCryptoKey(args[1])) {
            return rejectTypeError("SubtleCrypto.exportKey requires a CryptoKey");
        }
        Rooted<Value> key{args[1]};
        if (bronze_truthy(
                key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Extractable).rawBits()) ==
            0) {
            return rejectDom("Key is not extractable", "InvalidAccessError");
        }
        std::vector<uint8_t> raw;
        readKeyRawBytes(key, raw);
        if (fmt == "raw") {
            Rooted<Value> buf{makeArrayBuffer(raw.data(), raw.size())};
            return rtPromiseResolveValue(buf);
        }
        Rooted<Value> jwk{Value(bronze_create_object())};
        Rooted<Value> kty{rtMakeString("oct")};
        Rooted<Value> kVal{rtMakeString(base64UrlEncode(raw.data(), raw.size()))};
        Rooted<Value> extVal{Value::fromBool(true)};
        setOwnProp(jwk, "kty", kty, /*enumerable=*/true);
        setOwnProp(jwk, "k", kVal, /*enumerable=*/true);
        Rooted<Value> keyAlg{key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Algorithm)};
        const char* jwkAlg = jwkAlgForKey(keyAlgName(key), keyAlg, raw.size());
        if (jwkAlg) {
            Rooted<Value> av{rtMakeString(jwkAlg)};
            setOwnProp(jwk, "alg", av, /*enumerable=*/true);
        }
        Rooted<Value> srcUsages{key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Usages)};
        const uint32_t ulen = srcUsages.get().asObject<ArrayHeader>()->length;
        Rooted<Value> ops{Value::fromObject(ArrayHeader::create(rtHeap(), ulen))};
        for (uint32_t i = 0; i < ulen; ++i) {
            Rooted<Value> el{srcUsages.get().asObject<ArrayHeader>()->getElem(i)};
            ops.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, el);
        }
        setOwnProp(jwk, "key_ops", ops, /*enumerable=*/true);
        setOwnProp(jwk, "ext", extVal, /*enumerable=*/true);
        return rtPromiseResolveValue(jwk);
    });
}

bool getHmacKeyHash(Rooted<Value>& key, CryptoHashAlg& halg) {
    Rooted<Value> alg{key.get().asObject<ObjectHeader>()->internalSlot(KeySlot::Algorithm)};
    Rooted<Value> hk{rtMakeString("hash")};
    Rooted<Value> hv{Value(bronze_elem_get(alg.get().rawBits(), hk.get().rawBits()))};
    const char* canon = nullptr;
    return parseHashAlg(hv.get(), halg, canon);
}

uint64_t subtleSign(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 3) return rejectTypeError("SubtleCrypto.sign requires 3 arguments");
        std::string algUp;
        if (!extractAlgName(args[0], algUp) || algUp != "HMAC") {
            return rejectDom("Unsupported sign algorithm", "NotSupportedError");
        }
        if (!isCryptoKey(args[1])) return rejectTypeError("SubtleCrypto.sign requires a CryptoKey");
        Rooted<Value> key{args[1]};
        if (keyAlgName(key) != "HMAC" || !keyHasUsage(key, "sign")) {
            return rejectDom("Key does not support HMAC sign", "InvalidAccessError");
        }
        std::vector<uint8_t> data;
        if (!appendBufferSource(args[2], data)) {
            return rejectTypeError("SubtleCrypto.sign data must be a BufferSource");
        }
        CryptoHashAlg halg = CryptoHashAlg::Sha256;
        if (!getHmacKeyHash(key, halg)) {
            return rejectDom("Invalid HMAC key hash", "OperationError");
        }
        std::vector<uint8_t> keyBytes;
        readKeyRawBytes(key, keyBytes);
        const std::vector<uint8_t> mac =
            computeHmac(halg, keyBytes.data(), keyBytes.size(), data.data(), data.size());
        Rooted<Value> buf{makeArrayBuffer(mac.data(), mac.size())};
        return rtPromiseResolveValue(buf);
    });
}

uint64_t subtleVerify(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 4) return rejectTypeError("SubtleCrypto.verify requires 4 arguments");
        std::string algUp;
        if (!extractAlgName(args[0], algUp) || algUp != "HMAC") {
            return rejectDom("Unsupported verify algorithm", "NotSupportedError");
        }
        if (!isCryptoKey(args[1])) {
            return rejectTypeError("SubtleCrypto.verify requires a CryptoKey");
        }
        Rooted<Value> key{args[1]};
        if (keyAlgName(key) != "HMAC" || !keyHasUsage(key, "verify")) {
            return rejectDom("Key does not support HMAC verify", "InvalidAccessError");
        }
        std::vector<uint8_t> sig;
        std::vector<uint8_t> data;
        if (!appendBufferSource(args[2], sig) || !appendBufferSource(args[3], data)) {
            return rejectTypeError("SubtleCrypto.verify signature/data must be BufferSources");
        }
        CryptoHashAlg halg = CryptoHashAlg::Sha256;
        if (!getHmacKeyHash(key, halg)) {
            return rejectDom("Invalid HMAC key hash", "OperationError");
        }
        std::vector<uint8_t> keyBytes;
        readKeyRawBytes(key, keyBytes);
        const std::vector<uint8_t> mac =
            computeHmac(halg, keyBytes.data(), keyBytes.size(), data.data(), data.size());
        const bool ok =
            (sig.size() == mac.size()) && constantTimeEqual(sig.data(), mac.data(), mac.size());
        Rooted<Value> res{Value::fromBool(ok)};
        return rtPromiseResolveValue(res);
    });
}

uint64_t subtleAesCrypt(uint64_t thisBits, uint32_t argc, const uint64_t* argv, bool isEncrypt) {
    RootedArgs args{argc, argv};
    return runAsyncSubtle(thisBits, [&]() -> Value {
        if (argc < 3) {
            return rejectTypeError(isEncrypt ? "SubtleCrypto.encrypt requires 3 arguments"
                                             : "SubtleCrypto.decrypt requires 3 arguments");
        }
        std::string algUp;
        if (!extractAlgName(args[0], algUp) || (algUp != "AES-CBC" && algUp != "AES-GCM")) {
            return rejectDom("Unsupported cipher algorithm", "NotSupportedError");
        }
        if (!args[0].isObject()) return rejectTypeError("AES algorithm must be an object");
        if (!isCryptoKey(args[1])) return rejectTypeError("AES operation requires a CryptoKey");
        Rooted<Value> algObj{args[0]};
        Rooted<Value> key{args[1]};
        const char* reqUsage = isEncrypt ? "encrypt" : "decrypt";
        if (keyAlgName(key) != algUp || !keyHasUsage(key, reqUsage)) {
            return rejectDom("Key does not match algorithm or usage", "InvalidAccessError");
        }
        std::vector<uint8_t> data;
        if (!appendBufferSource(args[2], data)) {
            return rejectTypeError("AES data must be a BufferSource");
        }
        Rooted<Value> ivK{rtMakeString("iv")};
        Rooted<Value> ivV{Value(bronze_elem_get(algObj.get().rawBits(), ivK.get().rawBits()))};
        std::vector<uint8_t> iv;
        if (!appendBufferSource(ivV.get(), iv)) {
            return rejectTypeError("AES algorithm.iv must be a BufferSource");
        }
        std::vector<uint8_t> keyBytes;
        readKeyRawBytes(key, keyBytes);
        std::vector<uint8_t> out;

        if (algUp == "AES-CBC") {
            if (iv.size() != 16) {
                return rejectDom("AES-CBC iv must be 16 bytes", "OperationError");
            }
            const bool ok =
                isEncrypt ? aesCbcEncrypt(keyBytes.data(), keyBytes.size(), iv.data(), data.data(),
                                          data.size(), out)
                          : aesCbcDecrypt(keyBytes.data(), keyBytes.size(), iv.data(), data.data(),
                                          data.size(), out);
            if (!ok) return rejectDom("AES-CBC operation failed", "OperationError");
        } else {
            if (iv.empty()) {
                return rejectDom("AES-GCM iv must not be empty", "OperationError");
            }
            std::vector<uint8_t> aad;
            Rooted<Value> aadK{rtMakeString("additionalData")};
            Rooted<Value> aadV{Value(bronze_elem_get(algObj.get().rawBits(), aadK.get().rawBits()))};
            if (!aadV.get().isUndefined()) {
                if (!appendBufferSource(aadV.get(), aad)) {
                    return rejectTypeError("AES-GCM additionalData must be a BufferSource");
                }
            }
            size_t tagBits = 128;
            Rooted<Value> tlK{rtMakeString("tagLength")};
            Rooted<Value> tlV{Value(bronze_elem_get(algObj.get().rawBits(), tlK.get().rawBits()))};
            if (!tlV.get().isUndefined()) {
                const double d = rtToNumber(tlV.get());
                if (d != 32.0 && d != 64.0 && d != 96.0 && d != 104.0 && d != 112.0 &&
                    d != 120.0 && d != 128.0) {
                    return rejectDom("Invalid AES-GCM tagLength", "OperationError");
                }
                tagBits = static_cast<size_t>(d);
            }
            const bool ok =
                isEncrypt ? aesGcmEncrypt(keyBytes.data(), keyBytes.size(), iv.data(), iv.size(),
                                          aad.data(), aad.size(), data.data(), data.size(),
                                          tagBits / 8, out)
                          : aesGcmDecrypt(keyBytes.data(), keyBytes.size(), iv.data(), iv.size(),
                                          aad.data(), aad.size(), data.data(), data.size(),
                                          tagBits / 8, out);
            if (!ok) return rejectDom("AES-GCM operation failed", "OperationError");
        }
        Rooted<Value> buf{makeArrayBuffer(out.data(), out.size())};
        return rtPromiseResolveValue(buf);
    });
}

uint64_t subtleEncrypt(uint64_t, uint64_t t, uint32_t c, const uint64_t* v) {
    return subtleAesCrypt(t, c, v, /*isEncrypt=*/true);
}

uint64_t subtleDecrypt(uint64_t, uint64_t t, uint32_t c, const uint64_t* v) {
    return subtleAesCrypt(t, c, v, /*isEncrypt=*/false);
}

}  // namespace

bool isSubtleCryptoValue(Value v) noexcept { return isSubtle(v); }
bool isCryptoKeyValue(Value v) noexcept { return isCryptoKey(v); }
Value subtleRejectTypeError(const char* msg) { return rejectTypeError(msg); }
Value subtleRejectDom(const char* msg, const char* domName) { return rejectDom(msg, domName); }
bool subtleExtractAlgName(Value algVal, std::string& upperOut) {
    return extractAlgName(algVal, upperOut);
}
bool subtleParseHashAlg(Value v, CryptoHashAlg& algOut, const char*& canonName) {
    return parseHashAlg(v, algOut, canonName);
}
bool subtleReadUsagesList(Value usagesVal, std::vector<std::string>& out) {
    return readUsagesList(usagesVal, out);
}
bool subtleUsagesAllowed(const std::vector<std::string>& usages, const char* const* allowed,
                         size_t allowedCount) {
    return usagesAllowed(usages, allowed, allowedCount);
}
bool subtleKeyHasUsage(Rooted<Value>& key, const char* usage) { return keyHasUsage(key, usage); }
std::string subtleKeyAlgName(Rooted<Value>& key) { return keyAlgName(key); }
bool subtleReadKeyRawBytes(Rooted<Value>& key, std::vector<uint8_t>& out) {
    return readKeyRawBytes(key, out);
}
Value subtleMakeCryptoKeyObj(bool extractable, Rooted<Value>& algObj,
                             const std::vector<std::string>& usages, const uint8_t* raw,
                             size_t rawLen) {
    return makeCryptoKeyObj(extractable, algObj, usages, raw, rawLen);
}
Value subtleMakeHmacKeyAlgObj(const char* hashName, size_t bitLen) {
    return makeHmacKeyAlgObj(hashName, bitLen);
}
Value subtleMakeAesKeyAlgObj(const char* aesName, size_t bitLen) {
    return makeAesKeyAlgObj(aesName, bitLen);
}

void initSubtleCryptoBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("CryptoKey", cryptoKeyCtorImpl, 0, w.cryptoKeyCtor, w.cryptoKeyProto);
    {
        Rooted<Value> proto{w.cryptoKeyProto};
        setProtoGetter(proto, "type", keyGetType);
        setProtoGetter(proto, "extractable", keyGetExtractable);
        setProtoGetter(proto, "algorithm", keyGetAlgorithm);
        setProtoGetter(proto, "usages", keyGetUsages);
        w.cryptoKeyProto = proto.get();
    }

    buildWebClass("SubtleCrypto", subtleCryptoCtorImpl, 0, w.subtleCryptoCtor, w.subtleCryptoProto);
    {
        Rooted<Value> proto{w.subtleCryptoProto};
        setProtoMethod(proto, "digest", subtleDigest, 2, 2);
        setProtoMethod(proto, "generateKey", subtleGenerateKey, 3, 3);
        setProtoMethod(proto, "importKey", subtleImportKey, 5, 5);
        setProtoMethod(proto, "exportKey", subtleExportKey, 2, 2);
        setProtoMethod(proto, "sign", subtleSign, 3, 3);
        setProtoMethod(proto, "verify", subtleVerify, 4, 4);
        setProtoMethod(proto, "encrypt", subtleEncrypt, 3, 3);
        setProtoMethod(proto, "decrypt", subtleDecrypt, 3, 3);
        installSubtleKdfMethods(proto);
        w.subtleCryptoProto = proto.get();
    }

    ObjectHeader* subtleHdr = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtRootShapeForPrototype(w.subtleCryptoProto), 1);
    subtleHdr->header.flags = HeapKind::Plain;
    subtleHdr->setInternalSlot(0, Value::fromDouble(kBrandSubtleCrypto));
    w.subtleCryptoObj = Value::fromObject(subtleHdr);
}

}  // namespace bronze::runtime::web_detail
