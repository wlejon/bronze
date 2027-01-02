#include "runtime/builtin_web_internal.h"
#include "runtime/web_crypto_primitives.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

template <class Fn>
uint64_t runAsyncKdf(uint64_t thisBits, Fn&& body) {
    if (!isSubtleCryptoValue(Value(thisBits))) {
        return subtleRejectTypeError("SubtleCrypto method called on incompatible receiver")
            .rawBits();
    }
    Value caught;
    Rooted<Value> res{Value::fromUndefined()};
    if (rtTryCatch([&] { res.set(body()); }, caught)) {
        Rooted<Value> err{caught};
        Rooted<Value> p{rtNewPromise()};
        rtRejectPromise(p, err);
        return p.get().rawBits();
    }
    return res.get().rawBits();
}

Value deriveKdfBytes(Rooted<Value>& algVal, Rooted<Value>& baseKey, const char* reqUsage,
                     size_t bitLen, std::vector<uint8_t>& outBytes) {
    std::string algUp;
    if (!subtleExtractAlgName(algVal.get(), algUp) || (algUp != "PBKDF2" && algUp != "HKDF")) {
        return subtleRejectDom("Unsupported key derivation algorithm", "NotSupportedError");
    }
    if (!algVal.get().isObject()) {
        return subtleRejectTypeError("Key derivation algorithm must be an object");
    }
    if (!isCryptoKeyValue(baseKey.get())) {
        return subtleRejectTypeError("SubtleCrypto derive requires a CryptoKey");
    }
    if (subtleKeyAlgName(baseKey) != algUp || !subtleKeyHasUsage(baseKey, reqUsage)) {
        return subtleRejectDom("Key does not match algorithm or usage", "InvalidAccessError");
    }
    if (bitLen % 8 != 0) {
        return subtleRejectDom("Derived length must be a multiple of 8 bits", "OperationError");
    }
    const size_t byteLen = bitLen / 8;

    Rooted<Value> hk{rtMakeString("hash")};
    Rooted<Value> hv{Value(bronze_elem_get(algVal.get().rawBits(), hk.get().rawBits()))};
    CryptoHashAlg halg = CryptoHashAlg::Sha256;
    const char* hashName = nullptr;
    if (!subtleParseHashAlg(hv.get(), halg, hashName)) {
        return subtleRejectDom("Unsupported hash algorithm for KDF", "NotSupportedError");
    }

    Rooted<Value> sk{rtMakeString("salt")};
    Rooted<Value> sv{Value(bronze_elem_get(algVal.get().rawBits(), sk.get().rawBits()))};
    std::vector<uint8_t> salt;
    if (!appendBufferSource(sv.get(), salt)) {
        return subtleRejectTypeError("KDF algorithm.salt must be a BufferSource");
    }

    std::vector<uint8_t> keyBytes;
    subtleReadKeyRawBytes(baseKey, keyBytes);

    if (algUp == "PBKDF2") {
        Rooted<Value> ik{rtMakeString("iterations")};
        Rooted<Value> iv{Value(bronze_elem_get(algVal.get().rawBits(), ik.get().rawBits()))};
        const double iterD = rtToNumber(iv.get());
        if (!std::isfinite(iterD) || iterD <= 0.0 || iterD > 4294967295.0 ||
            std::floor(iterD) != iterD) {
            return subtleRejectDom("PBKDF2 iterations must be a positive integer", "OperationError");
        }
        if (!pbkdf2Hmac(halg, keyBytes.data(), keyBytes.size(), salt.data(), salt.size(),
                        static_cast<uint32_t>(iterD), byteLen, outBytes)) {
            return subtleRejectDom("PBKDF2 derivation failed", "OperationError");
        }
    } else {
        Rooted<Value> infK{rtMakeString("info")};
        Rooted<Value> infV{Value(bronze_elem_get(algVal.get().rawBits(), infK.get().rawBits()))};
        std::vector<uint8_t> info;
        if (!appendBufferSource(infV.get(), info)) {
            return subtleRejectTypeError("HKDF algorithm.info must be a BufferSource");
        }
        if (!hkdfDerive(halg, keyBytes.data(), keyBytes.size(), salt.data(), salt.size(),
                        info.data(), info.size(), byteLen, outBytes)) {
            return subtleRejectDom("HKDF derivation failed", "OperationError");
        }
    }
    return Value::fromUndefined();
}

uint64_t subtleDeriveBits(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncKdf(thisBits, [&]() -> Value {
        if (argc < 3) return subtleRejectTypeError("SubtleCrypto.deriveBits requires 3 arguments");
        if (args[2].isNull() || args[2].isUndefined()) {
            return subtleRejectDom("deriveBits length must be a non-negative integer",
                                   "OperationError");
        }
        const double d = rtToNumber(args[2]);
        if (!std::isfinite(d) || d < 0.0 || std::floor(d) != d ||
            d > static_cast<double>(kMaxSubtleBitLength)) {
            return subtleRejectDom("deriveBits length must be a non-negative integer",
                                   "OperationError");
        }
        const size_t bitLen = static_cast<size_t>(d);
        Rooted<Value> algVal{args[0]};
        Rooted<Value> baseKey{args[1]};
        std::vector<uint8_t> outBytes;
        Value errProm = deriveKdfBytes(algVal, baseKey, "deriveBits", bitLen, outBytes);
        if (!errProm.isUndefined()) return errProm;
        Rooted<Value> buf{makeArrayBuffer(outBytes.data(), outBytes.size())};
        return rtPromiseResolveValue(buf);
    });
}

uint64_t subtleDeriveKey(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    return runAsyncKdf(thisBits, [&]() -> Value {
        if (argc < 5) return subtleRejectTypeError("SubtleCrypto.deriveKey requires 5 arguments");
        Rooted<Value> algVal{args[0]};
        Rooted<Value> baseKey{args[1]};
        Rooted<Value> derivedAlg{args[2]};
        const bool extractable = bronze_truthy(args[3].rawBits()) != 0;
        std::vector<std::string> usages;
        subtleReadUsagesList(args[4], usages);

        std::string targetUp;
        if (!subtleExtractAlgName(derivedAlg.get(), targetUp)) {
            return subtleRejectDom("Unsupported derivedKeyType algorithm", "NotSupportedError");
        }
        if (!derivedAlg.get().isObject()) {
            return subtleRejectTypeError("derivedKeyType must be an object");
        }

        if (targetUp == "AES-CBC" || targetUp == "AES-GCM") {
            static constexpr const char* kAesUsages[] = {"encrypt", "decrypt", "wrapKey",
                                                         "unwrapKey"};
            if (!subtleUsagesAllowed(usages, kAesUsages, 4)) {
                return subtleRejectDom("Invalid key usages for derived AES key", "SyntaxError");
            }
            Rooted<Value> lk{rtMakeString("length")};
            Rooted<Value> lv{
                Value(bronze_elem_get(derivedAlg.get().rawBits(), lk.get().rawBits()))};
            const double d = rtToNumber(lv.get());
            if (d != 128.0 && d != 192.0 && d != 256.0) {
                return subtleRejectDom("Derived AES key length must be 128, 192, or 256",
                                       "OperationError");
            }
            const size_t bitLen = static_cast<size_t>(d);
            std::vector<uint8_t> raw;
            Value errProm = deriveKdfBytes(algVal, baseKey, "deriveKey", bitLen, raw);
            if (!errProm.isUndefined()) return errProm;
            Rooted<Value> keyAlg{subtleMakeAesKeyAlgObj(targetUp.c_str(), bitLen)};
            Rooted<Value> key{
                subtleMakeCryptoKeyObj(extractable, keyAlg, usages, raw.data(), raw.size())};
            return rtPromiseResolveValue(key);
        }

        if (targetUp == "HMAC") {
            static constexpr const char* kHmacUsages[] = {"sign", "verify"};
            if (!subtleUsagesAllowed(usages, kHmacUsages, 2)) {
                return subtleRejectDom("Invalid key usages for derived HMAC key", "SyntaxError");
            }
            Rooted<Value> hk{rtMakeString("hash")};
            Rooted<Value> hv{
                Value(bronze_elem_get(derivedAlg.get().rawBits(), hk.get().rawBits()))};
            CryptoHashAlg halg = CryptoHashAlg::Sha256;
            const char* hashName = nullptr;
            if (!subtleParseHashAlg(hv.get(), halg, hashName)) {
                return subtleRejectDom("Unsupported derived HMAC hash", "NotSupportedError");
            }
            size_t bitLen = hashBlockSize(halg) * 8;
            Rooted<Value> lk{rtMakeString("length")};
            Rooted<Value> lv{
                Value(bronze_elem_get(derivedAlg.get().rawBits(), lk.get().rawBits()))};
            if (!lv.get().isUndefined()) {
                const double d = rtToNumber(lv.get());
                if (!std::isfinite(d) || d <= 0.0 || std::floor(d) != d ||
                    d > static_cast<double>(kMaxSubtleBitLength) ||
                    static_cast<size_t>(d) % 8 != 0) {
                    return subtleRejectDom("Invalid derived HMAC key length", "OperationError");
                }
                bitLen = static_cast<size_t>(d);
            }
            std::vector<uint8_t> raw;
            Value errProm = deriveKdfBytes(algVal, baseKey, "deriveKey", bitLen, raw);
            if (!errProm.isUndefined()) return errProm;
            Rooted<Value> keyAlg{subtleMakeHmacKeyAlgObj(hashName, bitLen)};
            Rooted<Value> key{
                subtleMakeCryptoKeyObj(extractable, keyAlg, usages, raw.data(), raw.size())};
            return rtPromiseResolveValue(key);
        }

        return subtleRejectDom("Unsupported derivedKeyType algorithm", "NotSupportedError");
    });
}

}  // namespace

Value importSubtleKdfKey(const std::string& fmt, const std::string& algUp, bool extractable,
                         const std::vector<std::string>& usages, const std::vector<uint8_t>& raw) {
    if (fmt != "raw") {
        return subtleRejectDom("KDF importKey only supports 'raw' format", "NotSupportedError");
    }
    if (extractable) {
        return subtleRejectDom("PBKDF2/HKDF keys cannot be extractable", "SyntaxError");
    }
    static constexpr const char* kKdfUsages[] = {"deriveBits", "deriveKey"};
    if (!subtleUsagesAllowed(usages, kKdfUsages, 2)) {
        return subtleRejectDom("Invalid key usages for KDF", "SyntaxError");
    }
    Rooted<Value> keyAlg{Value(bronze_create_object())};
    Rooted<Value> nm{rtMakeString(algUp)};
    setOwnProp(keyAlg, "name", nm, /*enumerable=*/true);
    Rooted<Value> key{subtleMakeCryptoKeyObj(false, keyAlg, usages, raw.data(), raw.size())};
    return rtPromiseResolveValue(key);
}

void installSubtleKdfMethods(Rooted<Value>& proto) {
    setProtoMethod(proto, "deriveBits", subtleDeriveBits, 3, 3);
    setProtoMethod(proto, "deriveKey", subtleDeriveKey, 5, 5);
}

}  // namespace bronze::runtime::web_detail
