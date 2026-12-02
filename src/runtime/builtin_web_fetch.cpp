#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/iterator.h"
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
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

std::string normalizeBlobType(const StringHeader* s) {
    const std::vector<uint16_t> units = rtStringUnits(s);
    std::string out;
    out.reserve(units.size());
    for (uint16_t u : units) {
        if (u < 0x20u || u > 0x7Eu) return "";
        char c = static_cast<char>(u);
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        out.push_back(c);
    }
    return out;
}

Value makeResolvedBytesPromise(const std::vector<uint8_t>& bytes) {
    Rooted<Value> arr{makeUint8Array(bytes.data(), bytes.size())};
    return rtPromiseResolveValue(arr);
}

Value makeResolvedArrayBufferPromise(const std::vector<uint8_t>& bytes) {
    Rooted<Value> buf{makeArrayBuffer(bytes.data(), bytes.size())};
    return rtPromiseResolveValue(buf);
}

Value makeResolvedTextPromise(const std::vector<uint8_t>& bytes) {
    Rooted<Value> str{decodeUtf8ToString(bytes.data(), bytes.size(), /*fatal=*/false,
                                         /*ignoreBOM=*/false)};
    return rtPromiseResolveValue(str);
}

Value createBlobInstance(const std::vector<uint8_t>& bytes, const std::string& type) {
    ObjectHeader* inst = ObjectHeader::create(
        rtHeap(), rtArena(), webBuiltins().blobCtor.asObject<FunctionHeader>()->instance_shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> backing{makeUint8Array(bytes.data(), bytes.size())};
    Rooted<Value> sizeVal{Value::fromDouble(static_cast<double>(bytes.size()))};
    Rooted<Value> typeVal{rtMakeString(type)};
    setOwnProp(self, "__bronze_bytes", backing, /*enumerable=*/false);
    setOwnProp(self, "size", sizeVal, /*enumerable=*/true);
    setOwnProp(self, "type", typeVal, /*enumerable=*/true);
    return self.get();
}

uint64_t blobCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        ObjectHeader* inst = ObjectHeader::create(
            rtHeap(), rtArena(), webBuiltins().blobCtor.asObject<FunctionHeader>()->instance_shape);
        inst->header.flags = HeapKind::Plain;
        self.set(Value::fromObject(inst));
    }
    RootedArgs args{argc, argv};
    std::vector<uint8_t> bytes;
    if (argc > 0 && !args[0].isUndefined() && !args[0].isNull()) {
        Rooted<Value> parts{args[0]};
        Rooted<Value> rec{Value(bronze_iter_open(parts.get().rawBits()))};
        rtCloseIteratorOnThrow(rec, [&] {
            while (bronze_iter_step(rec.get().rawBits())) {
                Rooted<Value> item{Value(bronze_iter_value(rec.get().rawBits()))};
                if (readInternalBytes(item, bytes)) continue;
                if (appendBufferSource(item.get(), bytes)) continue;
                Rooted<Value> str{rtValueToString(item.get())};
                appendUtf8FromString(str.get().asString<StringHeader>(), bytes);
            }
        });
    }
    std::string type;
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> opts{args[1]};
        Rooted<Value> tk{rtMakeString("type")};
        Rooted<Value> tv{Value(bronze_elem_get(opts.get().rawBits(), tk.get().rawBits()))};
        if (!tv.get().isUndefined()) {
            Rooted<Value> ts{rtValueToString(tv.get())};
            type = normalizeBlobType(ts.get().asString<StringHeader>());
        }
    }
    Rooted<Value> backing{makeUint8Array(bytes.data(), bytes.size())};
    Rooted<Value> sizeVal{Value::fromDouble(static_cast<double>(bytes.size()))};
    Rooted<Value> typeVal{rtMakeString(type)};
    setOwnProp(self, "__bronze_bytes", backing, /*enumerable=*/false);
    setOwnProp(self, "size", sizeVal, /*enumerable=*/true);
    setOwnProp(self, "type", typeVal, /*enumerable=*/true);
    return self.get().rawBits();
}

uint64_t blobSlice(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    RootedArgs args{argc, argv};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Blob.prototype.slice called on incompatible receiver").rawBits();
    }
    const int64_t size = static_cast<int64_t>(bytes.size());
    auto clampIdx = [size](double d) -> int64_t {
        if (std::isnan(d)) return 0;
        if (d < 0) return std::max<int64_t>(size + static_cast<int64_t>(std::trunc(d)), 0);
        return std::min<int64_t>(static_cast<int64_t>(std::trunc(d)), size);
    };
    const int64_t start =
        (argc > 0 && !args[0].isUndefined()) ? clampIdx(rtToNumber(args[0])) : 0;
    const int64_t end =
        (argc > 1 && !args[1].isUndefined()) ? clampIdx(rtToNumber(args[1])) : size;
    std::string type;
    if (argc > 2 && !args[2].isUndefined()) {
        Rooted<Value> ts{rtValueToString(args[2])};
        type = normalizeBlobType(ts.get().asString<StringHeader>());
    }
    std::vector<uint8_t> sliced;
    if (end > start) sliced.assign(bytes.begin() + start, bytes.begin() + end);
    return createBlobInstance(sliced, type).rawBits();
}

uint64_t blobBytes(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Blob.prototype.bytes called on incompatible receiver").rawBits();
    }
    return makeResolvedBytesPromise(bytes).rawBits();
}

uint64_t blobArrayBuffer(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Blob.prototype.arrayBuffer called on incompatible receiver")
            .rawBits();
    }
    return makeResolvedArrayBufferPromise(bytes).rawBits();
}

uint64_t blobText(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Blob.prototype.text called on incompatible receiver").rawBits();
    }
    return makeResolvedTextPromise(bytes).rawBits();
}

void initResponseFields(Rooted<Value>& self, const std::vector<uint8_t>& bytes, int status,
                        const std::string& statusText, Rooted<Value>& headersVal) {
    Rooted<Value> backing{makeUint8Array(bytes.data(), bytes.size())};
    Rooted<Value> statusVal{Value::fromDouble(static_cast<double>(status))};
    Rooted<Value> stVal{rtMakeString(statusText)};
    Rooted<Value> okVal{Value::fromBool(status >= 200 && status <= 299)};
    Rooted<Value> usedVal{Value::fromBool(false)};
    setOwnProp(self, "__bronze_bytes", backing, /*enumerable=*/false);
    setOwnProp(self, "status", statusVal, /*enumerable=*/true);
    setOwnProp(self, "statusText", stVal, /*enumerable=*/true);
    setOwnProp(self, "ok", okVal, /*enumerable=*/true);
    setOwnProp(self, "bodyUsed", usedVal, /*enumerable=*/true);
    setOwnProp(self, "headers", headersVal, /*enumerable=*/true);
}

void parseResponseInit(Rooted<Value>& initVal, int& status, std::string& statusText,
                       Rooted<Value>& headersInit) {
    if (!initVal.get().isObject()) return;
    Rooted<Value> sk{rtMakeString("status")};
    Rooted<Value> sv{Value(bronze_elem_get(initVal.get().rawBits(), sk.get().rawBits()))};
    if (!sv.get().isUndefined()) {
        const double d = rtToNumber(sv.get());
        const int s = std::isfinite(d) ? static_cast<int>(std::trunc(d)) : -1;
        if (s < 200 || s > 599) rtThrowRangeError("Response status must be in range [200, 599]");
        status = s;
    }
    Rooted<Value> stk{rtMakeString("statusText")};
    Rooted<Value> stv{Value(bronze_elem_get(initVal.get().rawBits(), stk.get().rawBits()))};
    if (!stv.get().isUndefined()) {
        Rooted<Value> s{rtValueToString(stv.get())};
        statusText = rtUtf8Chars(s.get().asString<StringHeader>());
    }
    Rooted<Value> hk{rtMakeString("headers")};
    headersInit.set(Value(bronze_elem_get(initVal.get().rawBits(), hk.get().rawBits())));
}

uint64_t responseCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (!self.get().isObject() ||
        self.get().asObject<HeapObjectHeader>()->flags != HeapKind::Plain) {
        ObjectHeader* inst = ObjectHeader::create(
            rtHeap(), rtArena(),
            webBuiltins().responseCtor.asObject<FunctionHeader>()->instance_shape);
        inst->header.flags = HeapKind::Plain;
        self.set(Value::fromObject(inst));
    }
    RootedArgs args{argc, argv};
    std::vector<uint8_t> bytes;
    if (argc > 0 && !args[0].isUndefined() && !args[0].isNull()) {
        Rooted<Value> body{args[0]};
        if (!readInternalBytes(body, bytes) && !appendBufferSource(body.get(), bytes)) {
            Rooted<Value> str{rtValueToString(body.get())};
            appendUtf8FromString(str.get().asString<StringHeader>(), bytes);
        }
    }
    int status = 200;
    std::string statusText;
    Rooted<Value> headersInit{Value::fromUndefined()};
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> initVal{args[1]};
        parseResponseInit(initVal, status, statusText, headersInit);
    }
    Rooted<Value> headersVal{createHeadersFromInit(headersInit.get())};
    initResponseFields(self, bytes, status, statusText, headersVal);
    return self.get().rawBits();
}

uint64_t responseStaticJson(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    Rooted<Value> jsonVal{rtJsonStringify(argc > 0 ? args[0] : Value::fromUndefined(),
                                          Value::fromUndefined(), Value::fromUndefined())};
    if (!jsonVal.get().isString()) {
        return rtThrowTypeError("Response.json: value is not JSON serializable").rawBits();
    }
    std::vector<uint8_t> bytes;
    appendUtf8FromString(jsonVal.get().asString<StringHeader>(), bytes);
    int status = 200;
    std::string statusText;
    Rooted<Value> headersInit{Value::fromUndefined()};
    if (argc > 1 && args[1].isObject()) {
        Rooted<Value> initVal{args[1]};
        parseResponseInit(initVal, status, statusText, headersInit);
    }
    Rooted<Value> headersVal{createHeadersFromInit(headersInit.get())};
    {
        Rooted<Value> hasKey{rtMakeString("has")};
        Rooted<Value> ctKey{rtMakeString("content-type")};
        RootedBlock hasArgs(1);
        hasArgs.set(0, ctKey.get());
        Value hasFn(bronze_elem_get(headersVal.get().rawBits(), hasKey.get().rawBits()));
        if (rtIsCallableValue(hasFn) &&
            bronze_truthy(bronze_dynamic_call(hasFn.rawBits(), headersVal.get().rawBits(), 1,
                                              hasArgs.data())) == 0) {
            Rooted<Value> setKey{rtMakeString("set")};
            Rooted<Value> setFn{Value(bronze_elem_get(headersVal.get().rawBits(), setKey.get().rawBits()))};
            RootedBlock setArgs(2);
            setArgs.set(0, ctKey.get());
            setArgs.set(1, rtMakeString("application/json"));
            if (rtIsCallableValue(setFn.get())) {
                bronze_dynamic_call(setFn.get().rawBits(), headersVal.get().rawBits(), 2,
                                    setArgs.data());
            }
        }
    }
    ObjectHeader* inst = ObjectHeader::create(
        rtHeap(), rtArena(), webBuiltins().responseCtor.asObject<FunctionHeader>()->instance_shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    initResponseFields(self, bytes, status, statusText, headersVal);
    return self.get().rawBits();
}

uint64_t responseBytes(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Response.prototype.bytes called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> used{Value::fromBool(true)};
    setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);
    return makeResolvedBytesPromise(bytes).rawBits();
}

uint64_t responseArrayBuffer(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Response.prototype.arrayBuffer called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> used{Value::fromBool(true)};
    setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);
    return makeResolvedArrayBufferPromise(bytes).rawBits();
}

uint64_t responseText(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Response.prototype.text called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> used{Value::fromBool(true)};
    setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);
    return makeResolvedTextPromise(bytes).rawBits();
}

uint64_t responseJson(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Response.prototype.json called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> used{Value::fromBool(true)};
    setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);
    Rooted<Value> strVal{decodeUtf8ToString(bytes.data(), bytes.size(), /*fatal=*/false,
                                            /*ignoreBOM=*/false)};
    const std::string utf8 = rtUtf8Chars(strVal.get().asString<StringHeader>());
    Value caught;
    Rooted<Value> parsed{Value::fromUndefined()};
    if (rtTryCatch([&] { parsed.set(rtJsonParse(utf8)); }, caught)) {
        Rooted<Value> reason{caught};
        Rooted<Value> prom{rtNewPromise()};
        rtRejectPromise(prom, reason);
        return prom.get().rawBits();
    }
    return rtPromiseResolveValue(parsed).rawBits();
}

}  // namespace

void initBlobAndResponseBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("Blob", blobCtorImpl, 0, w.blobCtor, w.blobProto);
    {
        Rooted<Value> proto{w.blobProto};
        setProtoMethod(proto, "slice", blobSlice, 3, 0);
        setProtoMethod(proto, "bytes", blobBytes, 0, 0);
        setProtoMethod(proto, "arrayBuffer", blobArrayBuffer, 0, 0);
        setProtoMethod(proto, "text", blobText, 0, 0);
        w.blobProto = proto.get();
    }

    buildWebClass("Response", responseCtorImpl, 0, w.responseCtor, w.responseProto);
    {
        Rooted<Value> proto{w.responseProto};
        setProtoMethod(proto, "bytes", responseBytes, 0, 0);
        setProtoMethod(proto, "arrayBuffer", responseArrayBuffer, 0, 0);
        setProtoMethod(proto, "text", responseText, 0, 0);
        setProtoMethod(proto, "json", responseJson, 0, 0);
        w.responseProto = proto.get();
    }
    {
        Rooted<Value> ctorRoot{w.responseCtor};
        rtEnsureFunctionProperties(ctorRoot);
        Rooted<Value> jsonKey{rtMakeString("json")};
        Rooted<Value> jsonFn{rtNativeFunction(responseStaticJson, 2, "json", 1)};
        ctorRoot.get().asObject<ObjectHeader>()->setProp(
            rtHeap(), rtArena(), jsonKey, jsonFn, /*ic=*/nullptr, /*enumerable=*/false,
            /*defineOwn=*/true, /*receiver=*/nullptr, /*refused=*/nullptr, /*writable=*/true,
            /*configurable=*/true);
        w.responseCtor = ctorRoot.get();
    }
}

}  // namespace bronze::runtime::web_detail
