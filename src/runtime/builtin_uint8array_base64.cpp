// ES2026 Uint8Array Base64 & Hex methods (proposal-arraybuffer-base64):
//   - Uint8Array.fromBase64(string, options?)
//   - Uint8Array.fromHex(string)
//   - Uint8Array.prototype.toBase64(options?)
//   - Uint8Array.prototype.toHex()
//   - Uint8Array.prototype.setFromBase64(string, options?)
//   - Uint8Array.prototype.setFromHex(string)

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

enum class B64Alphabet { Base64, Base64Url };
enum class LastChunkHandling { Loose, Strict, StopBeforePartial };

struct B64DecodeOptions {
    B64Alphabet alphabet = B64Alphabet::Base64;
    LastChunkHandling lastChunk = LastChunkHandling::Loose;
};

struct B64EncodeOptions {
    B64Alphabet alphabet = B64Alphabet::Base64;
    bool omitPadding = false;
};

bool isAsciiWhitespace(uint16_t c) noexcept {
    return c == 0x09 || c == 0x0A || c == 0x0C || c == 0x0D || c == 0x20;
}

int b64DecodeChar(uint16_t c, B64Alphabet alpha) noexcept {
    if (c >= 'A' && c <= 'Z') return static_cast<int>(c - 'A');
    if (c >= 'a' && c <= 'z') return static_cast<int>(c - 'a' + 26);
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0' + 52);
    if (alpha == B64Alphabet::Base64) {
        if (c == '+') return 62;
        if (c == '/') return 63;
    } else {
        if (c == '-') return 62;
        if (c == '_') return 63;
    }
    return -1;
}

int hexDecodeChar(uint16_t c) noexcept {
    if (c >= '0' && c <= '9') return static_cast<int>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<int>(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return static_cast<int>(c - 'A' + 10);
    return -1;
}

bool requireUint8Brand(Value self, const char* method) {
    if (!self.isObject() || self.asObject<HeapObjectHeader>()->flags != TypedArrayHeader::kFlags) {
        rtThrowTypeError(std::string("Uint8Array.prototype.") + method +
                         " requires a Uint8Array receiver");
        return false;
    }
    auto* ta = self.asObject<TypedArrayHeader>();
    if (ta->elementKind() != ElementKind::Uint8) {
        rtThrowTypeError(std::string("Uint8Array.prototype.") + method +
                         " requires a Uint8Array receiver");
        return false;
    }
    return true;
}

bool requireUint8ArrayReceiver(Value self, const char* method) {
    if (!requireUint8Brand(self, method)) return false;
    auto* ta = self.asObject<TypedArrayHeader>();
    if (ta->buffer.asObject<ArrayBufferHeader>()->isDetached() || ta->isOutOfBounds()) {
        rtThrowTypeError(std::string("Uint8Array.prototype.") + method +
                         " called on a detached or out-of-bounds buffer");
        return false;
    }
    return true;
}

Value getOptionProp(Rooted<Value>& opts, const char* name) {
    Rooted<Value> key{rtMakeString(name)};
    return Value(bronze_elem_get(opts.get().rawBits(), key.get().rawBits()));
}

bool parseAlphabetOption(Rooted<Value>& opts, B64Alphabet& out) {
    Rooted<Value> val{getOptionProp(opts, "alphabet")};
    if (val.get().isUndefined()) {
        out = B64Alphabet::Base64;
        return true;
    }
    if (!val.get().isString()) {
        rtThrowTypeError("options.alphabet must be \"base64\" or \"base64url\"");
        return false;
    }
    const std::string s = rtUtf8Chars(val.get().asString<StringHeader>());
    if (s == "base64") {
        out = B64Alphabet::Base64;
        return true;
    }
    if (s == "base64url") {
        out = B64Alphabet::Base64Url;
        return true;
    }
    rtThrowTypeError("options.alphabet must be \"base64\" or \"base64url\"");
    return false;
}

bool parseEncodeOptions(Value optsVal, B64EncodeOptions& out) {
    if (optsVal.isUndefined()) return true;
    if (!optsVal.isObject()) {
        rtThrowTypeError("options must be an object");
        return false;
    }
    Rooted<Value> opts{optsVal};
    if (!parseAlphabetOption(opts, out.alphabet)) return false;
    Rooted<Value> omit{getOptionProp(opts, "omitPadding")};
    out.omitPadding = bronze_truthy(omit.get().rawBits()) != 0;
    return true;
}

bool parseDecodeOptions(Value optsVal, B64DecodeOptions& out) {
    if (optsVal.isUndefined()) return true;
    if (!optsVal.isObject()) {
        rtThrowTypeError("options must be an object");
        return false;
    }
    Rooted<Value> opts{optsVal};
    if (!parseAlphabetOption(opts, out.alphabet)) return false;
    Rooted<Value> lch{getOptionProp(opts, "lastChunkHandling")};
    if (!lch.get().isUndefined()) {
        if (!lch.get().isString()) {
            rtThrowTypeError("options.lastChunkHandling must be a valid string");
            return false;
        }
        const std::string s = rtUtf8Chars(lch.get().asString<StringHeader>());
        if (s == "loose") out.lastChunk = LastChunkHandling::Loose;
        else if (s == "strict") out.lastChunk = LastChunkHandling::Strict;
        else if (s == "stop-before-partial") out.lastChunk = LastChunkHandling::StopBeforePartial;
        else {
            rtThrowTypeError("options.lastChunkHandling must be \"loose\", \"strict\", or \"stop-before-partial\"");
            return false;
        }
    }
    return true;
}

struct B64DecodeResult {
    size_t read = 0;
    std::vector<uint8_t> bytes;
    const char* error = nullptr;
};

// Core ECMA-262 FromBase64 decoder. Records any SyntaxError in `res.error`
// without throwing so `setFromBase64` can commit already-decoded bytes first.
bool decodeBase64String(const StringHeader* str, const B64DecodeOptions& opts, size_t maxBytes,
                        B64DecodeResult& res) {
    const uint32_t len = str->getLength();
    res.read = 0;
    res.bytes.clear();
    res.error = nullptr;
    if (maxBytes == 0) return true;

    uint8_t chunk[4];
    int chunkLen = 0;
    uint32_t index = 0;
    uint32_t chunkStartIndex = 0;

    auto emitBytes = [&](int n, uint8_t b0, uint8_t b1, uint8_t b2) {
        if (n >= 1) res.bytes.push_back(b0);
        if (n >= 2) res.bytes.push_back(b1);
        if (n >= 3) res.bytes.push_back(b2);
    };

    while (true) {
        // Skip ASCII whitespace
        while (index < len && isAsciiWhitespace(str->charAt(index))) ++index;
        if (index == len) {
            if (chunkLen == 0) {
                res.read = index;
                return true;
            }
            if (opts.lastChunk == LastChunkHandling::StopBeforePartial) {
                res.read = chunkStartIndex;
                return true;
            }
            if (opts.lastChunk == LastChunkHandling::Strict) {
                res.error = "Invalid base64: missing padding";
                return false;
            }
            if (chunkLen == 1) {
                res.error = "Invalid base64: single trailing character";
                return false;
            }
            if (chunkLen == 2) {
                if (res.bytes.size() + 1 > maxBytes) {
                    res.read = chunkStartIndex;
                    return true;
                }
                emitBytes(1, static_cast<uint8_t>((chunk[0] << 2) | (chunk[1] >> 4)), 0, 0);
            } else {
                if (res.bytes.size() + 2 > maxBytes) {
                    res.read = chunkStartIndex;
                    return true;
                }
                emitBytes(2, static_cast<uint8_t>((chunk[0] << 2) | (chunk[1] >> 4)),
                          static_cast<uint8_t>(((chunk[1] & 0x0F) << 4) | (chunk[2] >> 2)), 0);
            }
            res.read = index;
            return true;
        }

        const uint16_t c = str->charAt(index);
        if (c == '=') {
            if (chunkLen < 2) {
                res.error = "Invalid base64: unexpected '='";
                return false;
            }
            ++index;
            while (index < len && isAsciiWhitespace(str->charAt(index))) ++index;
            if (chunkLen == 2) {
                if (index == len) {
                    if (opts.lastChunk == LastChunkHandling::StopBeforePartial) {
                        res.read = chunkStartIndex;
                        return true;
                    }
                    res.error = "Invalid base64: incomplete padding";
                    return false;
                }
                if (str->charAt(index) != '=') {
                    res.error = "Invalid base64: expected second '='";
                    return false;
                }
                ++index;
                while (index < len && isAsciiWhitespace(str->charAt(index))) ++index;
            }
            if (index < len) {
                res.error = "Invalid base64: trailing characters after padding";
                return false;
            }
            if (chunkLen == 2) {
                if (opts.lastChunk == LastChunkHandling::Strict && (chunk[1] & 0x0F) != 0) {
                    res.error = "Invalid base64: non-zero padding bits";
                    return false;
                }
                if (res.bytes.size() + 1 > maxBytes) {
                    res.read = chunkStartIndex;
                    return true;
                }
                emitBytes(1, static_cast<uint8_t>((chunk[0] << 2) | (chunk[1] >> 4)), 0, 0);
            } else {
                if (opts.lastChunk == LastChunkHandling::Strict && (chunk[2] & 0x03) != 0) {
                    res.error = "Invalid base64: non-zero padding bits";
                    return false;
                }
                if (res.bytes.size() + 2 > maxBytes) {
                    res.read = chunkStartIndex;
                    return true;
                }
                emitBytes(2, static_cast<uint8_t>((chunk[0] << 2) | (chunk[1] >> 4)),
                          static_cast<uint8_t>(((chunk[1] & 0x0F) << 4) | (chunk[2] >> 2)), 0);
            }
            res.read = index;
            return true;
        }

        const int v = b64DecodeChar(c, opts.alphabet);
        if (v < 0) {
            res.error = "Invalid base64 character";
            return false;
        }
        if (chunkLen == 0) chunkStartIndex = index;
        chunk[chunkLen++] = static_cast<uint8_t>(v);
        ++index;

        if (chunkLen == 4) {
            if (res.bytes.size() + 3 > maxBytes) {
                res.read = chunkStartIndex;
                return true;
            }
            emitBytes(3, static_cast<uint8_t>((chunk[0] << 2) | (chunk[1] >> 4)),
                      static_cast<uint8_t>(((chunk[1] & 0x0F) << 4) | (chunk[2] >> 2)),
                      static_cast<uint8_t>(((chunk[2] & 0x03) << 6) | chunk[3]));
            chunkLen = 0;
            res.read = index;
            if (res.bytes.size() == maxBytes) {
                // If maxBytes is exactly reached, stop here (read points right after this chunk).
                return true;
            }
        }
    }
}

Value makeReadWrittenResult(size_t read, size_t written) {
    Rooted<Value> obj{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    Rooted<Value> kRead{rtMakeString("read")};
    Rooted<Value> vRead{Value::fromDouble(static_cast<double>(read))};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), kRead, vRead);
    Rooted<Value> kWritten{rtMakeString("written")};
    Rooted<Value> vWritten{Value::fromDouble(static_cast<double>(written))};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), kWritten, vWritten);
    return obj.get();
}

uint64_t uint8ToHex(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!requireUint8ArrayReceiver(self.get(), "toHex")) return Value::fromUndefined().rawBits();
    auto* ta = self.get().asObject<TypedArrayHeader>();
    const uint32_t len = ta->length;
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(static_cast<size_t>(len) * 2, '\0');
    const uint8_t* src = ta->bytes();
    for (uint32_t i = 0; i < len; ++i) {
        const uint8_t b = src[i];
        out[i * 2] = kHex[b >> 4];
        out[i * 2 + 1] = kHex[b & 0x0F];
    }
    return Value::fromString(
               StringHeader::createLatin1(rtHeap(), out.data(), static_cast<uint32_t>(out.size())))
        .rawBits();
}

uint64_t uint8ToBase64(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireUint8Brand(self.get(), "toBase64")) return Value::fromUndefined().rawBits();
    B64EncodeOptions opts;
    if (!parseEncodeOptions(args[0], opts)) return Value::fromUndefined().rawBits();
    if (!requireUint8ArrayReceiver(self.get(), "toBase64")) return Value::fromUndefined().rawBits();

    auto* ta = self.get().asObject<TypedArrayHeader>();
    const uint32_t len = ta->length;
    const uint8_t* src = ta->bytes();
    static constexpr char kStd[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char kUrl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* tbl = opts.alphabet == B64Alphabet::Base64 ? kStd : kUrl;

    std::string out;
    out.reserve(((static_cast<size_t>(len) + 2) / 3) * 4);
    uint32_t i = 0;
    for (; i + 3 <= len; i += 3) {
        const uint32_t v = (uint32_t(src[i]) << 16) | (uint32_t(src[i + 1]) << 8) | src[i + 2];
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(tbl[(v >> 6) & 63]);
        out.push_back(tbl[v & 63]);
    }
    const uint32_t rem = len - i;
    if (rem == 1) {
        const uint32_t v = uint32_t(src[i]) << 16;
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        if (!opts.omitPadding) {
            out.push_back('=');
            out.push_back('=');
        }
    } else if (rem == 2) {
        const uint32_t v = (uint32_t(src[i]) << 16) | (uint32_t(src[i + 1]) << 8);
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(tbl[(v >> 6) & 63]);
        if (!opts.omitPadding) out.push_back('=');
    }
    return Value::fromString(
               StringHeader::createLatin1(rtHeap(), out.data(), static_cast<uint32_t>(out.size())))
        .rawBits();
}

uint64_t uint8FromHex(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isString()) {
        return rtThrowTypeError("Uint8Array.fromHex requires a string argument").rawBits();
    }
    const auto* str = args[0].asString<StringHeader>();
    const uint32_t len = str->getLength();
    if ((len & 1u) != 0) {
        return rtThrowError(ErrorKind::SyntaxError, "Invalid hex string: odd length").rawBits();
    }
    std::vector<uint8_t> bytes(len / 2);
    for (uint32_t i = 0; i < len; i += 2) {
        const int hi = hexDecodeChar(str->charAt(i));
        const int lo = hexDecodeChar(str->charAt(i + 1));
        if (hi < 0 || lo < 0) {
            return rtThrowError(ErrorKind::SyntaxError, "Invalid hex character").rawBits();
        }
        bytes[i / 2] = static_cast<uint8_t>((hi << 4) | lo);
    }
    Value ta = rtNewTypedArray(ElementKind::Uint8, static_cast<uint32_t>(bytes.size()));
    if (!bytes.empty()) {
        std::memcpy(ta.asObject<TypedArrayHeader>()->bytes(), bytes.data(), bytes.size());
    }
    return ta.rawBits();
}

uint64_t uint8FromBase64(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!args[0].isString()) {
        return rtThrowTypeError("Uint8Array.fromBase64 requires a string argument").rawBits();
    }
    B64DecodeOptions opts;
    if (!parseDecodeOptions(args[1], opts)) return Value::fromUndefined().rawBits();
    B64DecodeResult res;
    if (!decodeBase64String(args[0].asString<StringHeader>(), opts, SIZE_MAX, res)) {
        return rtThrowError(ErrorKind::SyntaxError, res.error ? res.error : "Invalid base64")
            .rawBits();
    }
    Value ta = rtNewTypedArray(ElementKind::Uint8, static_cast<uint32_t>(res.bytes.size()));
    if (!res.bytes.empty()) {
        std::memcpy(ta.asObject<TypedArrayHeader>()->bytes(), res.bytes.data(), res.bytes.size());
    }
    return ta.rawBits();
}

uint64_t uint8SetFromHex(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireUint8ArrayReceiver(self.get(), "setFromHex")) return Value::fromUndefined().rawBits();
    if (!args[0].isString()) {
        return rtThrowTypeError("Uint8Array.prototype.setFromHex requires a string argument").rawBits();
    }
    const auto* str = args[0].asString<StringHeader>();
    const uint32_t len = str->getLength();
    if ((len & 1u) != 0) {
        return rtThrowError(ErrorKind::SyntaxError, "Invalid hex string: odd length").rawBits();
    }
    auto* ta = self.get().asObject<TypedArrayHeader>();
    const uint32_t maxBytes = ta->length;
    uint8_t* dst = ta->bytes();
    uint32_t written = 0;
    uint32_t read = 0;
    while (read + 2 <= len && written < maxBytes) {
        const int hi = hexDecodeChar(str->charAt(read));
        const int lo = hexDecodeChar(str->charAt(read + 1));
        if (hi < 0 || lo < 0) {
            return rtThrowError(ErrorKind::SyntaxError, "Invalid hex character").rawBits();
        }
        dst[written++] = static_cast<uint8_t>((hi << 4) | lo);
        read += 2;
    }
    return makeReadWrittenResult(read, written).rawBits();
}

uint64_t uint8SetFromBase64(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireUint8ArrayReceiver(self.get(), "setFromBase64")) return Value::fromUndefined().rawBits();
    if (!args[0].isString()) {
        return rtThrowTypeError("Uint8Array.prototype.setFromBase64 requires a string argument").rawBits();
    }
    B64DecodeOptions opts;
    if (!parseDecodeOptions(args[1], opts)) return Value::fromUndefined().rawBits();
    if (!requireUint8ArrayReceiver(self.get(), "setFromBase64")) return Value::fromUndefined().rawBits();

    const uint32_t maxBytes = self.get().asObject<TypedArrayHeader>()->length;
    B64DecodeResult res;
    const bool ok = decodeBase64String(args[0].asString<StringHeader>(), opts, maxBytes, res);
    auto* ta = self.get().asObject<TypedArrayHeader>();
    const size_t n = std::min<size_t>(res.bytes.size(), ta->length);
    if (n > 0) std::memcpy(ta->bytes(), res.bytes.data(), n);
    if (!ok) {
        return rtThrowError(ErrorKind::SyntaxError, res.error ? res.error : "Invalid base64")
            .rawBits();
    }
    return makeReadWrittenResult(res.read, n).rawBits();
}

}  // namespace

void rtInstallUint8ArrayBase64Hex(Rooted<Value>& ctor, Rooted<Value>& proto) {
    const NativeMethod protoMethods[] = {
        {"toBase64", uint8ToBase64, 0, 0},
        {"toHex", uint8ToHex, 0, 0},
        {"setFromBase64", uint8SetFromBase64, 1, 1},
        {"setFromHex", uint8SetFromHex, 1, 1},
    };
    rtDefineMethods(proto, protoMethods, std::size(protoMethods));

    const NativeMethod staticMethods[] = {
        {"fromBase64", uint8FromBase64, 1, 1},
        {"fromHex", uint8FromHex, 1, 1},
    };
    rtDefineMethods(ctor, staticMethods, std::size(staticMethods));
}

}  // namespace bronze::runtime
