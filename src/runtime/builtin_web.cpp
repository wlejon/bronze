#include "runtime/builtin_web.h"
#include "runtime/builtin_web_internal.h"

#include <algorithm>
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
#include "runtime/fatal.h"
#include "runtime/microtask.h"
#include "runtime/native_fn_memo.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/stack_trace.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace web_detail {

namespace {

thread_local WebBuiltins g_web;
thread_local bool g_webRootsRegistered = false;

void ensureWebRoots() {
    if (g_webRootsRegistered) return;
    g_webRootsRegistered = true;
    rtHeap().add_root_source([](const Heap::RootVisitor& visit) {
        visit(g_web.btoaFn);
        visit(g_web.atobFn);
        visit(g_web.queueMicrotaskFn);
        visit(g_web.setTimeoutFn);
        visit(g_web.clearTimeoutFn);
        visit(g_web.setIntervalFn);
        visit(g_web.clearIntervalFn);
        visit(g_web.domExceptionCtor);
        visit(g_web.domExceptionProto);
        visit(g_web.textEncoderCtor);
        visit(g_web.textEncoderProto);
        visit(g_web.textDecoderCtor);
        visit(g_web.textDecoderProto);
        visit(g_web.blobCtor);
        visit(g_web.blobProto);
        visit(g_web.fileCtor);
        visit(g_web.fileProto);
        visit(g_web.formDataCtor);
        visit(g_web.formDataProto);
        visit(g_web.requestCtor);
        visit(g_web.requestProto);
        visit(g_web.responseCtor);
        visit(g_web.responseProto);
        visit(g_web.abortSignalCtor);
        visit(g_web.abortSignalProto);
        visit(g_web.abortControllerCtor);
        visit(g_web.abortControllerProto);
        visit(g_web.structuredCloneFn);
        visit(g_web.readableStreamCtor);
        visit(g_web.readableStreamProto);
        visit(g_web.readableStreamDefaultControllerCtor);
        visit(g_web.readableStreamDefaultControllerProto);
        visit(g_web.readableStreamDefaultReaderCtor);
        visit(g_web.readableStreamDefaultReaderProto);
        visit(g_web.textEncoderStreamCtor);
        visit(g_web.textEncoderStreamProto);
        visit(g_web.textDecoderStreamCtor);
        visit(g_web.textDecoderStreamProto);
        visit(g_web.writableStreamCtor);
        visit(g_web.writableStreamProto);
        visit(g_web.writableStreamDefaultWriterCtor);
        visit(g_web.writableStreamDefaultWriterProto);
        visit(g_web.writableStreamDefaultControllerCtor);
        visit(g_web.writableStreamDefaultControllerProto);
        visit(g_web.transformStreamCtor);
        visit(g_web.transformStreamProto);
        visit(g_web.transformStreamDefaultControllerCtor);
        visit(g_web.transformStreamDefaultControllerProto);
        visit(g_web.compressionStreamCtor);
        visit(g_web.compressionStreamProto);
        visit(g_web.decompressionStreamCtor);
        visit(g_web.decompressionStreamProto);
        visit(g_web.urlSearchParamsCtor);
        visit(g_web.urlSearchParamsProto);
        visit(g_web.urlCtor);
        visit(g_web.urlProto);
        visit(g_web.urlPatternCtor);
        visit(g_web.urlPatternProto);
        visit(g_web.navigatorCtor);
        visit(g_web.navigatorProto);
        visit(g_web.navigatorObj);
        visit(g_web.countQueuingStrategyCtor);
        visit(g_web.countQueuingStrategyProto);
        visit(g_web.byteLengthQueuingStrategyCtor);
        visit(g_web.byteLengthQueuingStrategyProto);
        visit(g_web.eventCtor);
        visit(g_web.eventProto);
        visit(g_web.customEventCtor);
        visit(g_web.customEventProto);
        visit(g_web.eventTargetCtor);
        visit(g_web.eventTargetProto);
        visit(g_web.messageEventCtor);
        visit(g_web.messageEventProto);
        visit(g_web.messagePortCtor);
        visit(g_web.messagePortProto);
        visit(g_web.messageChannelCtor);
        visit(g_web.messageChannelProto);
        visit(g_web.broadcastChannelCtor);
        visit(g_web.broadcastChannelProto);
        visit(g_web.headersCtor);
        visit(g_web.headersProto);
        visit(g_web.cryptoCtor);
        visit(g_web.cryptoProto);
        visit(g_web.cryptoObj);
        visit(g_web.subtleCryptoCtor);
        visit(g_web.subtleCryptoProto);
        visit(g_web.subtleCryptoObj);
        visit(g_web.cryptoKeyCtor);
        visit(g_web.cryptoKeyProto);
        visit(g_web.webPairIterProto);
    });
}

bool isValidStrictUtf8(const uint8_t* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        if (c < 0x80u) {
            ++i;
        } else if (c >= 0xC2u && c <= 0xDFu) {
            if (i + 1 >= n || (p[i + 1] & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if (c >= 0xE0u && c <= 0xEFu) {
            if (i + 2 >= n || (p[i + 1] & 0xC0u) != 0x80u || (p[i + 2] & 0xC0u) != 0x80u) return false;
            if (c == 0xE0u && p[i + 1] < 0xA0u) return false;
            if (c == 0xEDu && p[i + 1] >= 0xA0u) return false;
            i += 3;
        } else if (c >= 0xF0u && c <= 0xF4u) {
            if (i + 3 >= n || (p[i + 1] & 0xC0u) != 0x80u || (p[i + 2] & 0xC0u) != 0x80u ||
                (p[i + 3] & 0xC0u) != 0x80u) {
                return false;
            }
            if (c == 0xF0u && p[i + 1] < 0x90u) return false;
            if (c == 0xF4u && p[i + 1] >= 0x90u) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

int base64Value(uint16_t c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

uint64_t webBtoa(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc == 0) return rtThrowTypeError("btoa requires at least 1 argument").rawBits();
    Rooted<Value> strVal{rtValueToString(args[0])};
    const std::vector<uint16_t> units = rtStringUnits(strVal.get().asString<StringHeader>());
    std::vector<uint8_t> bytes;
    bytes.reserve(units.size());
    for (uint16_t u : units) {
        if (u > 0xFFu) {
            return rtThrow(makeDomException(
                "The string to be encoded contains characters outside of the Latin1 range.",
                "InvalidCharacterError")).rawBits();
        }
        bytes.push_back(static_cast<uint8_t>(u));
    }
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = bytes[i];
        const bool has1 = i + 1 < bytes.size();
        const bool has2 = i + 2 < bytes.size();
        const uint32_t b1 = has1 ? bytes[i + 1] : 0;
        const uint32_t b2 = has2 ? bytes[i + 2] : 0;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTable[(triple >> 18) & 0x3Fu]);
        out.push_back(kTable[(triple >> 12) & 0x3Fu]);
        out.push_back(has1 ? kTable[(triple >> 6) & 0x3Fu] : '=');
        out.push_back(has2 ? kTable[triple & 0x3Fu] : '=');
    }
    return Value::fromString(
               StringHeader::createLatin1(rtHeap(), out.data(), static_cast<uint32_t>(out.size())))
        .rawBits();
}

uint64_t webAtob(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc == 0) return rtThrowTypeError("atob requires at least 1 argument").rawBits();
    Rooted<Value> strVal{rtValueToString(args[0])};
    const std::vector<uint16_t> units = rtStringUnits(strVal.get().asString<StringHeader>());
    std::string clean;
    clean.reserve(units.size());
    for (uint16_t u : units) {
        if (u == '\t' || u == '\n' || u == '\f' || u == '\r' || u == ' ') continue;
        if (u > 0x7Fu) {
            return rtThrow(makeDomException(
                "The string to be decoded is not correctly encoded.",
                "InvalidCharacterError")).rawBits();
        }
        clean.push_back(static_cast<char>(u));
    }
    if (clean.size() % 4 == 0) {
        if (!clean.empty() && clean.back() == '=') clean.pop_back();
        if (!clean.empty() && clean.back() == '=') clean.pop_back();
    }
    if (clean.size() % 4 == 1) {
        return rtThrow(makeDomException(
            "The string to be decoded is not correctly encoded.",
            "InvalidCharacterError")).rawBits();
    }
    std::string out;
    out.reserve((clean.size() * 3) / 4);
    uint32_t accum = 0;
    int bits = 0;
    for (char ch : clean) {
        const int v = base64Value(static_cast<uint8_t>(ch));
        if (v < 0) {
            return rtThrow(makeDomException(
                "The string to be decoded is not correctly encoded.",
                "InvalidCharacterError")).rawBits();
        }
        accum = (accum << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((accum >> bits) & 0xFFu));
        }
    }
    return Value::fromString(
               StringHeader::createLatin1(rtHeap(), out.data(), static_cast<uint32_t>(out.size())))
        .rawBits();
}

uint64_t microtaskRunThunk(uint64_t envBits, uint64_t, uint32_t, const uint64_t*) {
    Rooted<Value> cb{Value(envBits)};
    return bronze_dynamic_call(cb.get().rawBits(), Value::fromUndefined().rawBits(), 0, nullptr);
}

uint64_t webQueueMicrotask(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc == 0 || !rtIsCallableValue(args[0])) {
        return rtThrowTypeError("queueMicrotask requires a callable callback").rawBits();
    }
    Rooted<Value> cb{args[0]};
    Rooted<Value> thunk{rtMakeNativeClosure(microtaskRunThunk, cb, 0)};
    rtEnqueueReactionJob(thunk.get(), Value::fromUndefined(), Value::fromUndefined(),
                         /*rejected=*/false);
    return Value::fromUndefined().rawBits();
}

int domExceptionLegacyCode(std::string_view name) {
    if (name == "IndexSizeError") return 1;
    if (name == "HierarchyRequestError") return 3;
    if (name == "WrongDocumentError") return 4;
    if (name == "InvalidCharacterError") return 5;
    if (name == "NoModificationAllowedError") return 7;
    if (name == "NotFoundError") return 8;
    if (name == "NotSupportedError") return 9;
    if (name == "InvalidStateError") return 11;
    if (name == "SyntaxError") return 12;
    if (name == "InvalidModificationError") return 13;
    if (name == "NamespaceError") return 14;
    if (name == "InvalidAccessError") return 15;
    if (name == "TypeMismatchError") return 17;
    if (name == "SecurityError") return 18;
    if (name == "NetworkError") return 19;
    if (name == "AbortError") return 20;
    if (name == "URLMismatchError") return 21;
    if (name == "QuotaExceededError") return 22;
    if (name == "TimeoutError") return 23;
    if (name == "DataCloneError") return 25;
    return 0;
}

uint64_t domExceptionCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        ObjectHeader* inst = ObjectHeader::create(
            rtHeap(), rtArena(), g_web.domExceptionCtor.asObject<FunctionHeader>()->instance_shape);
        inst->header.flags = HeapKind::Plain;
        self.set(Value::fromObject(inst));
    }
    RootedArgs args{argc, argv};
    Rooted<Value> msgVal{argc > 0 && !args[0].isUndefined() ? rtValueToString(args[0])
                                                            : rtMakeString("")};
    Rooted<Value> nameVal{argc > 1 && !args[1].isUndefined() ? rtValueToString(args[1])
                                                             : rtMakeString("Error")};
    const std::string nameStr = rtUtf8Chars(nameVal.get().asString<StringHeader>());
    Rooted<Value> codeVal{Value::fromDouble(static_cast<double>(domExceptionLegacyCode(nameStr)))};
    setOwnProp(self, "name", nameVal, /*enumerable=*/false);
    setOwnProp(self, "message", msgVal, /*enumerable=*/false);
    setOwnProp(self, "code", codeVal, /*enumerable=*/false);
    rtMarkErrorData(self);
    bronze_install_stack(self.get());
    return self.get().rawBits();
}

uint64_t textEncoderCtorImpl(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        ObjectHeader* inst = ObjectHeader::create(
            rtHeap(), rtArena(), g_web.textEncoderCtor.asObject<FunctionHeader>()->instance_shape);
        inst->header.flags = HeapKind::Plain;
        self.set(Value::fromObject(inst));
    }
    Rooted<Value> enc{rtMakeString("utf-8")};
    setOwnProp(self, "encoding", enc, /*enumerable=*/true);
    return self.get().rawBits();
}

uint64_t textEncoderEncode(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc == 0 || args[0].isUndefined()) return makeUint8Array(nullptr, 0).rawBits();
    Rooted<Value> strVal{rtValueToString(args[0])};
    std::vector<uint8_t> bytes;
    appendUtf8FromString(strVal.get().asString<StringHeader>(), bytes);
    return makeUint8Array(bytes.data(), bytes.size()).rawBits();
}

uint64_t textEncoderEncodeInto(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> srcVal{argc > 0 && !args[0].isUndefined() ? rtValueToString(args[0])
                                                            : rtMakeString("")};
    if (argc < 2 || !args[1].isObject() ||
        args[1].asObject<HeapObjectHeader>()->flags != TypedArrayHeader::kFlags ||
        args[1].asObject<TypedArrayHeader>()->elementKind() != ElementKind::Uint8) {
        return rtThrowTypeError("TextEncoder.prototype.encodeInto requires a Uint8Array").rawBits();
    }
    Rooted<Value> destVal{args[1]};
    const std::vector<uint16_t> units = rtStringUnits(srcVal.get().asString<StringHeader>());
    auto* ta = destVal.get().asObject<TypedArrayHeader>();
    const uint32_t cap = ta->isOutOfBounds() ? 0 : ta->length;
    uint8_t* dst = ta->bytes();
    uint32_t read = 0;
    uint32_t written = 0;
    for (size_t i = 0; i < units.size(); ++i) {
        uint32_t cp = units[i];
        uint32_t step = 1;
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
            if (i + 1 < units.size() && units[i + 1] >= 0xDC00u && units[i + 1] <= 0xDFFFu) {
                cp = 0x10000u +
                     ((static_cast<uint32_t>(cp - 0xD800u) << 10) | (units[i + 1] - 0xDC00u));
                step = 2;
            } else {
                cp = 0xFFFDu;
            }
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        std::vector<uint8_t> tmp;
        encodeCodePointUtf8(cp, tmp);
        if (written + tmp.size() > cap) break;
        std::memcpy(dst + written, tmp.data(), tmp.size());
        written += static_cast<uint32_t>(tmp.size());
        read += step;
        if (step == 2) ++i;
    }
    Rooted<Value> res{
        Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    res.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
    Rooted<Value> readVal{Value::fromDouble(static_cast<double>(read))};
    Rooted<Value> writtenVal{Value::fromDouble(static_cast<double>(written))};
    setOwnProp(res, "read", readVal, /*enumerable=*/true);
    setOwnProp(res, "written", writtenVal, /*enumerable=*/true);
    return res.get().rawBits();
}

bool isUtf8Label(std::string_view raw) {
    size_t b = 0;
    size_t e = raw.size();
    while (b < e && (raw[b] == ' ' || raw[b] == '\t' || raw[b] == '\n' || raw[b] == '\r' ||
                     raw[b] == '\f')) {
        ++b;
    }
    while (e > b && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\n' ||
                     raw[e - 1] == '\r' || raw[e - 1] == '\f')) {
        --e;
    }
    std::string norm;
    norm.reserve(e - b);
    for (size_t i = b; i < e; ++i) {
        char c = raw[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        norm.push_back(c);
    }
    return norm == "utf-8" || norm == "utf8" || norm == "unicode-1-1-utf-8" ||
           norm == "unicode11utf8" || norm == "unicode20utf8" || norm == "x-unicode20utf8";
}

uint64_t textDecoderCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        ObjectHeader* inst = ObjectHeader::create(
            rtHeap(), rtArena(), g_web.textDecoderCtor.asObject<FunctionHeader>()->instance_shape);
        inst->header.flags = HeapKind::Plain;
        self.set(Value::fromObject(inst));
    }
    RootedArgs args{argc, argv};
    if (argc > 0 && !args[0].isUndefined()) {
        Rooted<Value> labelVal{rtValueToString(args[0])};
        const std::string label = rtUtf8Chars(labelVal.get().asString<StringHeader>());
        if (!isUtf8Label(label)) {
            return rtThrowRangeError("TextDecoder: unsupported encoding label '" + label + "'")
                .rawBits();
        }
    }
    bool fatal = false;
    bool ignoreBOM = false;
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> opts{args[1]};
        Rooted<Value> fk{rtMakeString("fatal")};
        Value fv = Value(bronze_elem_get(opts.get().rawBits(), fk.get().rawBits()));
        fatal = bronze_truthy(fv.rawBits()) != 0;
        Rooted<Value> bk{rtMakeString("ignoreBOM")};
        Value bv = Value(bronze_elem_get(opts.get().rawBits(), bk.get().rawBits()));
        ignoreBOM = bronze_truthy(bv.rawBits()) != 0;
    }
    Rooted<Value> enc{rtMakeString("utf-8")};
    Rooted<Value> fatalVal{Value::fromBool(fatal)};
    Rooted<Value> bomVal{Value::fromBool(ignoreBOM)};
    setOwnProp(self, "encoding", enc, /*enumerable=*/true);
    setOwnProp(self, "fatal", fatalVal, /*enumerable=*/true);
    setOwnProp(self, "ignoreBOM", bomVal, /*enumerable=*/true);
    return self.get().rawBits();
}

uint64_t textDecoderDecode(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    bool fatal = false;
    bool ignoreBOM = false;
    if (self.get().isObject()) {
        Rooted<Value> fk{rtMakeString("fatal")};
        Value fv = Value(bronze_elem_get(self.get().rawBits(), fk.get().rawBits()));
        fatal = bronze_truthy(fv.rawBits()) != 0;
        Rooted<Value> bk{rtMakeString("ignoreBOM")};
        Value bv = Value(bronze_elem_get(self.get().rawBits(), bk.get().rawBits()));
        ignoreBOM = bronze_truthy(bv.rawBits()) != 0;
    }
    if (argc == 0 || args[0].isUndefined()) return rtMakeString("").rawBits();
    std::vector<uint8_t> bytes;
    if (!appendBufferSource(args[0], bytes)) {
        return rtThrowTypeError("TextDecoder.prototype.decode requires an ArrayBuffer or view")
            .rawBits();
    }
    return decodeUtf8ToString(bytes.data(), bytes.size(), fatal, ignoreBOM).rawBits();
}

void ensureWebBuiltins() {
    (void)rtHeap();
    if (g_web.btoaFn.isObject()) return;
    ensureWebRoots();

    g_web.btoaFn = rtNativeFunction(webBtoa, 1, "btoa", 1);
    g_web.atobFn = rtNativeFunction(webAtob, 1, "atob", 1);
    g_web.queueMicrotaskFn = rtNativeFunction(webQueueMicrotask, 1, "queueMicrotask", 1);

    Rooted<Value> errCtor{rtErrorConstructor("Error")};
    Value errProto = errCtor.get().asObject<FunctionHeader>()->prototype;
    buildWebClass("DOMException", domExceptionCtorImpl, 2, g_web.domExceptionCtor,
                  g_web.domExceptionProto, errProto);
    {
        // The legacy code constants (WebIDL: on the interface object and its
        // prototype; lockdown leaves them read-only).
        static constexpr std::pair<const char*, int> kCodes[] = {
            {"INDEX_SIZE_ERR", 1},           {"DOMSTRING_SIZE_ERR", 2},  {"HIERARCHY_REQUEST_ERR", 3},
            {"WRONG_DOCUMENT_ERR", 4},       {"INVALID_CHARACTER_ERR", 5}, {"NO_DATA_ALLOWED_ERR", 6},
            {"NO_MODIFICATION_ALLOWED_ERR", 7}, {"NOT_FOUND_ERR", 8},    {"NOT_SUPPORTED_ERR", 9},
            {"INUSE_ATTRIBUTE_ERR", 10},     {"INVALID_STATE_ERR", 11},  {"SYNTAX_ERR", 12},
            {"INVALID_MODIFICATION_ERR", 13}, {"NAMESPACE_ERR", 14},     {"INVALID_ACCESS_ERR", 15},
            {"VALIDATION_ERR", 16},          {"TYPE_MISMATCH_ERR", 17},  {"SECURITY_ERR", 18},
            {"NETWORK_ERR", 19},             {"ABORT_ERR", 20},          {"URL_MISMATCH_ERR", 21},
            {"QUOTA_EXCEEDED_ERR", 22},      {"TIMEOUT_ERR", 23},        {"INVALID_NODE_TYPE_ERR", 24},
            {"DATA_CLONE_ERR", 25},
        };
        Rooted<Value> ctor{g_web.domExceptionCtor};
        Rooted<Value> proto{g_web.domExceptionProto};
        for (const auto& [name, code] : kCodes) {
            Rooted<Value> v{Value::fromDouble(static_cast<double>(code))};
            setOwnProp(ctor, name, v, /*enumerable=*/true);
            setOwnProp(proto, name, v, /*enumerable=*/true);
        }
        g_web.domExceptionCtor = ctor.get();
        g_web.domExceptionProto = proto.get();
    }

    buildWebClass("TextEncoder", textEncoderCtorImpl, 0, g_web.textEncoderCtor,
                  g_web.textEncoderProto);
    {
        Rooted<Value> proto{g_web.textEncoderProto};
        setProtoMethod(proto, "encode", textEncoderEncode, 1, 0);
        setProtoMethod(proto, "encodeInto", textEncoderEncodeInto, 2, 2);
        g_web.textEncoderProto = proto.get();
    }

    buildWebClass("TextDecoder", textDecoderCtorImpl, 0, g_web.textDecoderCtor,
                  g_web.textDecoderProto);
    {
        Rooted<Value> proto{g_web.textDecoderProto};
        setProtoMethod(proto, "decode", textDecoderDecode, 2, 0);
        g_web.textDecoderProto = proto.get();
    }

    initEventBuiltins();
    initBlobAndResponseBuiltins();
    initFileAndFormDataBuiltins();
    initAbortAndCloneBuiltins();
    initTimerAndBroadcastBuiltins();
    initStreamsBuiltins();
    initStreamsExtBuiltins();
    initWritableBuiltins();
    initTransformBuiltins();
    initCompressionBuiltins();
    initUrlBuiltins();
    initUrlPatternBuiltins();
    initQueuingAndNavigatorBuiltins();
    initMessagingBuiltins();
    initSubtleCryptoBuiltins();
    initCryptoAndHeadersBuiltins();
    initRequestBuiltins();
}

}  // namespace

WebBuiltins& webBuiltins() { return g_web; }

void setOwnProp(Rooted<Value>& obj, const char* name, Rooted<Value>& val, bool enumerable) {
    Rooted<Value> key{rtMakeString(name)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, /*ic=*/nullptr,
                                                enumerable, /*defineOwn=*/true);
}

Value getHiddenProp(Rooted<Value>& obj, const char* name) {
    if (!obj.get().isObject()) return Value::fromUndefined();
    const uint16_t flags = obj.get().asObject<HeapObjectHeader>()->flags;
    if (flags != HeapKind::Plain) return Value::fromUndefined();
    Rooted<Value> key{rtMakeString(name)};
    auto* hdr = obj.get().asObject<ObjectHeader>();
    if (!hdr->shape) return Value::fromUndefined();
    PropertyKey pkey = PropertyKey::fromValue(key.get());
    uint32_t slot = 0;
    if (hdr->shape->lookupProperty(pkey, slot)) return hdr->getSlot(slot);
    if (hdr->shape->isDictionary()) {
        return Value(bronze_elem_get(obj.get().rawBits(), key.get().rawBits()));
    }
    return Value::fromUndefined();
}

void setProtoMethod(Rooted<Value>& proto, const char* name, bronze_fn_code code, uint32_t arity,
                    uint32_t length) {
    Rooted<Value> key{rtMakeString(name)};
    Rooted<Value> fn{rtNativeFunction(code, arity, name, length)};
    proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn, /*ic=*/nullptr,
                                                  /*enumerable=*/false, /*defineOwn=*/true);
}

void setProtoGetter(Rooted<Value>& proto, const char* name, bronze_fn_code getterCode) {
    Rooted<Value> key{rtMakeString(name)};
    std::string getterName = std::string("get ") + name;
    Rooted<Value> getter{rtNativeFunction(getterCode, 0, getterName.c_str(), 0)};
    Rooted<Value> setter{Value::fromUndefined()};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), proto, key, getter, setter,
                                 /*enumerable=*/true, /*configurable=*/true);
}

void setProtoAccessor(Rooted<Value>& proto, const char* name, bronze_fn_code getterCode,
                      bronze_fn_code setterCode) {
    Rooted<Value> key{rtMakeString(name)};
    std::string getterName = std::string("get ") + name;
    std::string setterName = std::string("set ") + name;
    Rooted<Value> getter{rtNativeFunction(getterCode, 0, getterName.c_str(), 0)};
    Rooted<Value> setter{rtNativeFunction(setterCode, 1, setterName.c_str(), 1)};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), proto, key, getter, setter,
                                 /*enumerable=*/true, /*configurable=*/true);
}

void setProtoSymbolMethod(Rooted<Value>& proto, Value sym, bronze_fn_code code, uint32_t arity,
                          const char* name, uint32_t length) {
    Rooted<Value> key{sym};
    Rooted<Value> fn{rtNativeFunction(code, arity, name, length)};
    proto.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn, /*ic=*/nullptr,
                                                  /*enumerable=*/false, /*defineOwn=*/true);
}

void setCtorStaticMethod(Rooted<Value>& ctor, const char* name, bronze_fn_code code,
                         uint32_t arity, uint32_t length) {
    rtEnsureFunctionProperties(ctor);
    Rooted<Value> key{rtMakeString(name)};
    Rooted<Value> fn{rtNativeFunction(code, arity, name, length)};
    ctor.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fn, /*ic=*/nullptr,
                                                 /*enumerable=*/false, /*defineOwn=*/true,
                                                 /*receiver=*/nullptr, /*refused=*/nullptr,
                                                 /*writable=*/true, /*configurable=*/true);
}

namespace {

constexpr double kBrandWebArrIter = 9007199254740930.0;

uint64_t webArrIterNext(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain ||
        self.get().asObject<ObjectHeader>()->internalSlotCount() != 3 ||
        self.get().asObject<ObjectHeader>()->internalSlot(0).rawBits() !=
            Value::fromDouble(kBrandWebArrIter).rawBits()) {
        return rtThrowTypeError("Iterator.prototype.next called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> arrVal{self.get().asObject<ObjectHeader>()->internalSlot(1)};
    const double idxD = self.get().asObject<ObjectHeader>()->internalSlot(2).asNumber();
    const uint32_t idx = static_cast<uint32_t>(idxD);
    if (!arrVal.get().isObject() ||
        arrVal.get().asObject<HeapObjectHeader>()->flags != HeapKind::Array ||
        idx >= arrVal.get().asObject<ArrayHeader>()->length) {
        Rooted<Value> undef{Value::fromUndefined()};
        return rtCreateIterResult(undef, true).rawBits();
    }
    Rooted<Value> item{arrVal.get().asObject<ArrayHeader>()->getElem(idx)};
    self.get().asObject<ObjectHeader>()->setInternalSlot(2, Value::fromDouble(idxD + 1.0));
    return rtCreateIterResult(item, false).rawBits();
}

}  // namespace

Value makeWebArrayIterator(Rooted<Value>& itemsArray) {
    auto& w = webBuiltins();
    if (!w.webPairIterProto.isObject()) {
        Rooted<Value> parent{rtIteratorSharedPrototype()};
        ObjectHeader* protoObj =
            ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(parent.get()));
        protoObj->header.flags = HeapKind::Plain;
        Rooted<Value> proto{Value::fromObject(protoObj)};
        setProtoMethod(proto, "next", webArrIterNext, 0, 0);
        w.webPairIterProto = proto.get();
    }
    ObjectHeader* it = ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtNewRootShape(w.webPairIterProto), 3);
    it->header.flags = HeapKind::Plain;
    it->setInternalSlot(0, Value::fromDouble(kBrandWebArrIter));
    it->setInternalSlot(1, itemsArray.get());
    it->setInternalSlot(2, Value::fromDouble(0.0));
    return Value::fromObject(it);
}

Shape* subclassShapeOr(uint64_t thisBits, Value baseCtor) {
    Shape* def = baseCtor.asObject<FunctionHeader>()->instance_shape;
    Value self(thisBits);
    if (self.isObject() && self.asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
        self.asObject<ObjectHeader>()->shape != nullptr &&
        self.asObject<ObjectHeader>()->shape->root != nullptr) {
        return rtDefaultRootShapeForPrototype(self.asObject<ObjectHeader>()->shape->root->prototype);
    }
    return def;
}

Value makeDomException(const char* message, const char* name) {
    RootedBlock args(2);
    args.set(0, rtMakeString(message));
    args.set(1, rtMakeString(name));
    return Value(bronze_construct(webBuiltins().domExceptionCtor.rawBits(), 2, args.data()));
}

void buildWebClass(const char* name, bronze_fn_code ctorCode, uint32_t ctorLength,
                   Value& ctorSlot, Value& protoSlot, Value parentProto, uint32_t arity) {
    // A class's constructor is no alias of anything, so its code pointer is
    // interned here first. Already interned means the linker folded its body
    // into another native's (`/OPT:ICF`), and the class would BE that
    // function object: give the body something of its own
    // (webIllegalConstructor).
    if (rtFunctionSingletonIndexOf(ctorCode) != UINT32_MAX) {
        fatal((std::string("internal: the constructor of ") + name +
               " shares its code with an interned native (identical bodies folded)")
                  .c_str());
    }
    Rooted<Value> ctor{
        rtNativeFunction(ctorCode, arity == kArityIsLength ? ctorLength : arity, name, ctorLength)};
    Rooted<Value> parent{parentProto.isObject() ? parentProto : rtObjectPrototype()};
    ObjectHeader* protoObj =
        ObjectHeader::create(rtHeap(), rtArena(), rtNewRootShape(parent.get()));
    protoObj->header.flags = HeapKind::Plain;
    Rooted<Value> proto{Value::fromObject(protoObj)};
    setOwnProp(proto, "constructor", ctor, /*enumerable=*/false);
    rtDefineToStringTag(proto, name);
    FunctionHeader* fn = ctor.get().asObject<FunctionHeader>();
    fn->prototype = proto.get();
    fn->instance_shape = rtNewRootShape(proto.get());
    ctorSlot = ctor.get();
    protoSlot = proto.get();
}

void encodeCodePointUtf8(uint32_t cp, std::vector<uint8_t>& out) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<uint8_t>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<uint8_t>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<uint8_t>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<uint8_t>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<uint8_t>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<uint8_t>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<uint8_t>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<uint8_t>(0x80u | (cp & 0x3Fu)));
    }
}

void appendUtf8FromString(const StringHeader* s, std::vector<uint8_t>& out) {
    if (!s || s->length == 0) return;
    if (s->isLatin1()) {
        const auto* p = reinterpret_cast<const uint8_t*>(s->latin1Data());
        out.reserve(out.size() + s->length);
        for (uint32_t i = 0; i < s->length; ++i) {
            const uint8_t ch = p[i];
            if (ch < 0x80u) {
                out.push_back(ch);
            } else {
                out.push_back(static_cast<uint8_t>(0xC0u | (ch >> 6)));
                out.push_back(static_cast<uint8_t>(0x80u | (ch & 0x3Fu)));
            }
        }
        return;
    }
    const std::vector<uint16_t> units = rtStringUnits(s);
    out.reserve(out.size() + units.size());
    for (size_t i = 0; i < units.size(); ++i) {
        const uint16_t u = units[i];
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 < units.size() && units[i + 1] >= 0xDC00u && units[i + 1] <= 0xDFFFu) {
                const uint32_t cp =
                    0x10000u + ((static_cast<uint32_t>(u - 0xD800u) << 10) | (units[i + 1] - 0xDC00u));
                encodeCodePointUtf8(cp, out);
                ++i;
            } else {
                encodeCodePointUtf8(0xFFFDu, out);
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            encodeCodePointUtf8(0xFFFDu, out);
        } else {
            encodeCodePointUtf8(u, out);
        }
    }
}

Value decodeUtf8ToString(const uint8_t* data, size_t len, bool fatal, bool ignoreBOM) {
    if (!ignoreBOM && len >= 3 && data[0] == 0xEFu && data[1] == 0xBBu && data[2] == 0xBFu) {
        data += 3;
        len -= 3;
    }
    if (fatal && !isValidStrictUtf8(data, len)) {
        return rtThrowTypeError("The encoded data was not valid for encoding utf-8");
    }
    return Value::fromString(StringHeader::createFromHostUTF8(
        rtHeap(), std::string_view(reinterpret_cast<const char*>(data), len)));
}

bool appendBufferSource(Value v, std::vector<uint8_t>& out) {
    if (!v.isObject()) return false;
    const uint16_t kind = v.asObject<HeapObjectHeader>()->flags;
    if (kind == ArrayBufferHeader::kFlags) {
        const auto* buf = v.asObject<ArrayBufferHeader>();
        if (!buf->isDetached() && buf->byteLength > 0) {
            const uint8_t* p = buf->data();
            out.insert(out.end(), p, p + buf->byteLength);
        }
        return true;
    }
    if (kind == TypedArrayHeader::kFlags) {
        const auto* ta = v.asObject<TypedArrayHeader>();
        if (!ta->isOutOfBounds()) {
            const uint32_t bl = ta->byteLength();
            if (bl > 0) {
                const uint8_t* p = ta->bytes();
                out.insert(out.end(), p, p + bl);
            }
        }
        return true;
    }
    if (kind == DataViewHeader::kFlags) {
        const auto* dv = v.asObject<DataViewHeader>();
        if (!dv->isOutOfBounds()) {
            const uint32_t bl = dv->trackedByteLength();
            if (bl > 0) {
                const uint8_t* p = dv->bytes();
                out.insert(out.end(), p, p + bl);
            }
        }
        return true;
    }
    return false;
}

Value makeUint8Array(const uint8_t* data, size_t len) {
    Rooted<Value> arr{rtNewTypedArray(ElementKind::Uint8, static_cast<uint32_t>(len))};
    if (len > 0) std::memcpy(arr.get().asObject<TypedArrayHeader>()->bytes(), data, len);
    return arr.get();
}

Value makeArrayBuffer(const uint8_t* data, size_t len) {
    Rooted<Value> buf{rtNewArrayBuffer(static_cast<uint32_t>(len))};
    if (len > 0) std::memcpy(buf.get().asObject<ArrayBufferHeader>()->data(), data, len);
    return buf.get();
}

bool readInternalBytes(Rooted<Value>& obj, std::vector<uint8_t>& out) {
    if (!obj.get().isObject() ||
        obj.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        return false;
    }
    Rooted<Value> key{rtMakeString("__bronze_bytes")};
    PropertyKey pkey = PropertyKey::fromValue(key.get());
    auto* hdr = obj.get().asObject<ObjectHeader>();
    uint32_t slot = 0;
    if (!hdr->shape || !hdr->shape->lookupProperty(pkey, slot)) return false;
    return appendBufferSource(hdr->getSlot(slot), out);
}

}  // namespace web_detail

Value rtWebBuiltin(const std::string& name) {
    using web_detail::webBuiltins;
    if (name == "btoa") { web_detail::ensureWebBuiltins(); return webBuiltins().btoaFn; }
    if (name == "atob") { web_detail::ensureWebBuiltins(); return webBuiltins().atobFn; }
    if (name == "queueMicrotask") { web_detail::ensureWebBuiltins(); return webBuiltins().queueMicrotaskFn; }
    if (name == "setTimeout") { web_detail::ensureWebBuiltins(); return webBuiltins().setTimeoutFn; }
    if (name == "clearTimeout") { web_detail::ensureWebBuiltins(); return webBuiltins().clearTimeoutFn; }
    if (name == "setInterval") { web_detail::ensureWebBuiltins(); return webBuiltins().setIntervalFn; }
    if (name == "clearInterval") { web_detail::ensureWebBuiltins(); return webBuiltins().clearIntervalFn; }
    if (name == "DOMException") { web_detail::ensureWebBuiltins(); return webBuiltins().domExceptionCtor; }
    if (name == "TextEncoder") { web_detail::ensureWebBuiltins(); return webBuiltins().textEncoderCtor; }
    if (name == "TextDecoder") { web_detail::ensureWebBuiltins(); return webBuiltins().textDecoderCtor; }
    if (name == "TextEncoderStream") { web_detail::ensureWebBuiltins(); return webBuiltins().textEncoderStreamCtor; }
    if (name == "TextDecoderStream") { web_detail::ensureWebBuiltins(); return webBuiltins().textDecoderStreamCtor; }
    if (name == "Blob") { web_detail::ensureWebBuiltins(); return webBuiltins().blobCtor; }
    if (name == "File") { web_detail::ensureWebBuiltins(); return webBuiltins().fileCtor; }
    if (name == "FormData") { web_detail::ensureWebBuiltins(); return webBuiltins().formDataCtor; }
    if (name == "Request") { web_detail::ensureWebBuiltins(); return webBuiltins().requestCtor; }
    if (name == "Response") { web_detail::ensureWebBuiltins(); return webBuiltins().responseCtor; }
    if (name == "AbortSignal") { web_detail::ensureWebBuiltins(); return webBuiltins().abortSignalCtor; }
    if (name == "AbortController") { web_detail::ensureWebBuiltins(); return webBuiltins().abortControllerCtor; }
    if (name == "structuredClone") { web_detail::ensureWebBuiltins(); return webBuiltins().structuredCloneFn; }
    if (name == "ReadableStream") { web_detail::ensureWebBuiltins(); return webBuiltins().readableStreamCtor; }
    if (name == "ReadableStreamDefaultReader") { web_detail::ensureWebBuiltins(); return webBuiltins().readableStreamDefaultReaderCtor; }
    if (name == "ReadableStreamDefaultController") { web_detail::ensureWebBuiltins(); return webBuiltins().readableStreamDefaultControllerCtor; }
    if (name == "WritableStream") { web_detail::ensureWebBuiltins(); return webBuiltins().writableStreamCtor; }
    if (name == "WritableStreamDefaultWriter") { web_detail::ensureWebBuiltins(); return webBuiltins().writableStreamDefaultWriterCtor; }
    if (name == "WritableStreamDefaultController") { web_detail::ensureWebBuiltins(); return webBuiltins().writableStreamDefaultControllerCtor; }
    if (name == "TransformStream") { web_detail::ensureWebBuiltins(); return webBuiltins().transformStreamCtor; }
    if (name == "TransformStreamDefaultController") { web_detail::ensureWebBuiltins(); return webBuiltins().transformStreamDefaultControllerCtor; }
    if (name == "CompressionStream") { web_detail::ensureWebBuiltins(); return webBuiltins().compressionStreamCtor; }
    if (name == "DecompressionStream") { web_detail::ensureWebBuiltins(); return webBuiltins().decompressionStreamCtor; }
    if (name == "URLSearchParams") { web_detail::ensureWebBuiltins(); return webBuiltins().urlSearchParamsCtor; }
    if (name == "URL") { web_detail::ensureWebBuiltins(); return webBuiltins().urlCtor; }
    if (name == "URLPattern") { web_detail::ensureWebBuiltins(); return webBuiltins().urlPatternCtor; }
    if (name == "Navigator") { web_detail::ensureWebBuiltins(); return webBuiltins().navigatorCtor; }
    if (name == "navigator") { web_detail::ensureWebBuiltins(); return webBuiltins().navigatorObj; }
    if (name == "CountQueuingStrategy") { web_detail::ensureWebBuiltins(); return webBuiltins().countQueuingStrategyCtor; }
    if (name == "ByteLengthQueuingStrategy") { web_detail::ensureWebBuiltins(); return webBuiltins().byteLengthQueuingStrategyCtor; }
    if (name == "Event") { web_detail::ensureWebBuiltins(); return webBuiltins().eventCtor; }
    if (name == "CustomEvent") { web_detail::ensureWebBuiltins(); return webBuiltins().customEventCtor; }
    if (name == "EventTarget") { web_detail::ensureWebBuiltins(); return webBuiltins().eventTargetCtor; }
    if (name == "MessageEvent") { web_detail::ensureWebBuiltins(); return webBuiltins().messageEventCtor; }
    if (name == "MessagePort") { web_detail::ensureWebBuiltins(); return webBuiltins().messagePortCtor; }
    if (name == "MessageChannel") { web_detail::ensureWebBuiltins(); return webBuiltins().messageChannelCtor; }
    if (name == "BroadcastChannel") { web_detail::ensureWebBuiltins(); return webBuiltins().broadcastChannelCtor; }
    if (name == "Headers") { web_detail::ensureWebBuiltins(); return webBuiltins().headersCtor; }
    if (name == "Crypto") { web_detail::ensureWebBuiltins(); return webBuiltins().cryptoCtor; }
    if (name == "CryptoKey") { web_detail::ensureWebBuiltins(); return webBuiltins().cryptoKeyCtor; }
    if (name == "SubtleCrypto") { web_detail::ensureWebBuiltins(); return webBuiltins().subtleCryptoCtor; }
    if (name == "crypto") { web_detail::ensureWebBuiltins(); return webBuiltins().cryptoObj; }
    return Value::fromUndefined();
}

}  // namespace bronze::runtime
