#include "runtime/builtin_web_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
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

uint64_t blobStream(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Blob.prototype.stream called on incompatible receiver").rawBits();
    }
    return makeSingleChunkReadableStream(bytes.data(), bytes.size()).rawBits();
}

enum class ResponseConsumeMode : uint32_t {
    Bytes = 0,
    ArrayBuffer = 1,
    Text = 2,
    Json = 3,
    Blob = 4,
    FormData = 5,
};

namespace PumpSlot {
enum : uint32_t { Reader, Chunks, OutProm, Mode, ContentType, kCount };
}

Value makeRejectedResponseTypeError(const char* msg) {
    Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError, msg)};
    Rooted<Value> p{rtNewPromise()};
    rtRejectPromise(p, err);
    return p.get();
}

std::string responseContentType(Rooted<Value>& self) {
    Rooted<Value> hk{rtMakeString("headers")};
    Rooted<Value> hdrs{Value(bronze_elem_get(self.get().rawBits(), hk.get().rawBits()))};
    if (!hdrs.get().isObject()) return "";
    Rooted<Value> gk{rtMakeString("get")};
    Rooted<Value> gfn{Value(bronze_elem_get(hdrs.get().rawBits(), gk.get().rawBits()))};
    if (!rtIsCallableValue(gfn.get())) return "";
    RootedBlock cargs(1);
    cargs.set(0, rtMakeString("content-type"));
    Value res(bronze_dynamic_call(gfn.get().rawBits(), hdrs.get().rawBits(), 1, cargs.data()));
    if (!res.isString()) return "";
    return rtUtf8Chars(res.asString<StringHeader>());
}

void settleConsumedBytes(Rooted<Value>& outProm, const std::vector<uint8_t>& bytes,
                         ResponseConsumeMode mode, const std::string& contentType) {
    switch (mode) {
        case ResponseConsumeMode::Bytes: {
            Rooted<Value> v{makeUint8Array(bytes.data(), bytes.size())};
            rtResolvePromise(outProm, v);
            return;
        }
        case ResponseConsumeMode::ArrayBuffer: {
            Rooted<Value> v{makeArrayBuffer(bytes.data(), bytes.size())};
            rtResolvePromise(outProm, v);
            return;
        }
        case ResponseConsumeMode::Text: {
            Rooted<Value> v{decodeUtf8ToString(bytes.data(), bytes.size(), /*fatal=*/false,
                                               /*ignoreBOM=*/false)};
            rtResolvePromise(outProm, v);
            return;
        }
        case ResponseConsumeMode::Json: {
            Rooted<Value> strVal{decodeUtf8ToString(bytes.data(), bytes.size(), /*fatal=*/false,
                                                    /*ignoreBOM=*/false)};
            const std::string utf8 = rtUtf8Chars(strVal.get().asString<StringHeader>());
            Value caught;
            Rooted<Value> parsed{Value::fromUndefined()};
            if (rtTryCatch([&] { parsed.set(rtJsonParse(utf8)); }, caught)) {
                Rooted<Value> reason{caught};
                rtRejectPromise(outProm, reason);
                return;
            }
            rtResolvePromise(outProm, parsed);
            return;
        }
        case ResponseConsumeMode::Blob: {
            Rooted<Value> v{createBlobInstance(bytes, contentType)};
            rtResolvePromise(outProm, v);
            return;
        }
        case ResponseConsumeMode::FormData: {
            Rooted<Value> fd{Value::fromUndefined()};
            if (!parseFormDataBytes(bytes, contentType, fd)) {
                Rooted<Value> err{rtNewErrorValue(
                    ErrorKind::TypeError, "Response.prototype.formData: could not parse body")};
                rtRejectPromise(outProm, err);
                return;
            }
            rtResolvePromise(outProm, fd);
            return;
        }
    }
}

void pumpResponseStream(Rooted<Value>& st);

uint64_t onResponseReadFul(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> res{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> dk{rtMakeString("done")};
    const bool done = bronze_truthy(bronze_elem_get(res.get().rawBits(), dk.get().rawBits())) != 0;
    Rooted<Value> chunks{st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::Chunks)};
    Rooted<Value> outProm{st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::OutProm)};
    if (done) {
        std::vector<uint8_t> bytes;
        const uint32_t len = chunks.get().asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < len; ++i) {
            appendBufferSource(chunks.get().asObject<ArrayHeader>()->getElem(i), bytes);
        }
        const auto mode = static_cast<ResponseConsumeMode>(
            static_cast<uint32_t>(
                st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::Mode).asNumber()));
        std::string ct;
        Value ctVal = st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::ContentType);
        if (ctVal.isString()) ct = rtUtf8Chars(ctVal.asString<StringHeader>());
        settleConsumedBytes(outProm, bytes, mode, ct);
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> vk{rtMakeString("value")};
    Rooted<Value> chunk{Value(bronze_elem_get(res.get().rawBits(), vk.get().rawBits()))};
    std::vector<uint8_t> probe;
    if (!appendBufferSource(chunk.get(), probe)) {
        Rooted<Value> reader{st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::Reader)};
        Value ignored;
        rtTryCatch([&] {
            Rooted<Value> ck{rtMakeString("cancel")};
            Rooted<Value> cfn{Value(bronze_elem_get(reader.get().rawBits(), ck.get().rawBits()))};
            if (rtIsCallableValue(cfn.get())) {
                bronze_dynamic_call(cfn.get().rawBits(), reader.get().rawBits(), 0, nullptr);
            }
        }, ignored);
        Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError,
                                          "Response stream chunk must be a Uint8Array/BufferSource")};
        rtRejectPromise(outProm, err);
        return Value::fromUndefined().rawBits();
    }
    const uint32_t idx = chunks.get().asObject<ArrayHeader>()->length;
    chunks.get().asObject<ArrayHeader>()->setElem(rtHeap(), idx, chunk);
    pumpResponseStream(st);
    return Value::fromUndefined().rawBits();
}

uint64_t onResponseReadRej(uint64_t envBits, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> st{Value(envBits)};
    RootedArgs args{argc, argv};
    Rooted<Value> err{argc > 0 ? args[0] : Value::fromUndefined()};
    Rooted<Value> outProm{st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::OutProm)};
    rtRejectPromise(outProm, err);
    return Value::fromUndefined().rawBits();
}

void pumpResponseStream(Rooted<Value>& st) {
    Rooted<Value> reader{st.get().asObject<ObjectHeader>()->internalSlot(PumpSlot::Reader)};
    Rooted<Value> rk{rtMakeString("read")};
    Rooted<Value> rfn{Value(bronze_elem_get(reader.get().rawBits(), rk.get().rawBits()))};
    Rooted<Value> rp{Value(bronze_dynamic_call(rfn.get().rawBits(), reader.get().rawBits(), 0, nullptr))};
    Rooted<Value> onFul{rtMakeNativeClosure(onResponseReadFul, st, 1)};
    Rooted<Value> onRej{rtMakeNativeClosure(onResponseReadRej, st, 1)};
    Rooted<Value> noCap{Value::fromUndefined()};
    rtPerformPromiseThen(rp, onFul, onRej, noCap);
}

void initResponseFields(Rooted<Value>& self, const std::vector<uint8_t>& bytes,
                        Rooted<Value>& streamVal, bool nullBody, int status,
                        const std::string& statusText, Rooted<Value>& headersVal,
                        const char* typeStr = "default", const char* urlStr = "") {
    Rooted<Value> backing{makeUint8Array(bytes.data(), bytes.size())};
    Rooted<Value> nullBodyVal{Value::fromBool(nullBody)};
    Rooted<Value> statusVal{Value::fromDouble(static_cast<double>(status))};
    Rooted<Value> stVal{rtMakeString(statusText)};
    Rooted<Value> okVal{Value::fromBool(status >= 200 && status <= 299)};
    Rooted<Value> usedVal{Value::fromBool(false)};
    Rooted<Value> respTypeVal{rtMakeString(typeStr)};
    Rooted<Value> respUrlVal{rtMakeString(urlStr)};
    Rooted<Value> redirVal{Value::fromBool(false)};
    setOwnProp(self, "__bronze_bytes", backing, /*enumerable=*/false);
    setOwnProp(self, "__bronze_stream", streamVal, /*enumerable=*/false);
    setOwnProp(self, "__bronze_null_body", nullBodyVal, /*enumerable=*/false);
    setOwnProp(self, "status", statusVal, /*enumerable=*/true);
    setOwnProp(self, "statusText", stVal, /*enumerable=*/true);
    setOwnProp(self, "ok", okVal, /*enumerable=*/true);
    setOwnProp(self, "type", respTypeVal, /*enumerable=*/true);
    setOwnProp(self, "url", respUrlVal, /*enumerable=*/true);
    setOwnProp(self, "redirected", redirVal, /*enumerable=*/true);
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
    std::string autoContentType;
    Rooted<Value> streamVal{Value::fromUndefined()};
    bool nullBody = true;
    if (argc > 0 && !args[0].isUndefined() && !args[0].isNull()) {
        nullBody = false;
        Rooted<Value> body{args[0]};
        if (isReadableStreamValue(body.get())) {
            streamVal.set(body.get());
        } else if (isFormDataObject(body.get())) {
            serializeFormDataBody(body, bytes, autoContentType);
        } else if (!readInternalBytes(body, bytes) && !appendBufferSource(body.get(), bytes)) {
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
    if (!autoContentType.empty()) {
        Rooted<Value> hasKey{rtMakeString("has")};
        Rooted<Value> ctKey{rtMakeString("content-type")};
        RootedBlock hasArgs(1);
        hasArgs.set(0, ctKey.get());
        Value hasFn(bronze_elem_get(headersVal.get().rawBits(), hasKey.get().rawBits()));
        if (rtIsCallableValue(hasFn) &&
            bronze_truthy(bronze_dynamic_call(hasFn.rawBits(), headersVal.get().rawBits(), 1,
                                              hasArgs.data())) == 0) {
            Rooted<Value> setKey{rtMakeString("set")};
            Rooted<Value> setFn{
                Value(bronze_elem_get(headersVal.get().rawBits(), setKey.get().rawBits()))};
            RootedBlock setArgs(2);
            setArgs.set(0, ctKey.get());
            setArgs.set(1, rtMakeString(autoContentType));
            if (rtIsCallableValue(setFn.get())) {
                bronze_dynamic_call(setFn.get().rawBits(), headersVal.get().rawBits(), 2,
                                    setArgs.data());
            }
        }
    }
    initResponseFields(self, bytes, streamVal, nullBody, status, statusText, headersVal);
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
    Rooted<Value> noStream{Value::fromUndefined()};
    initResponseFields(self, bytes, noStream, /*nullBody=*/false, status, statusText, headersVal);
    return self.get().rawBits();
}

uint64_t responseGetBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Response.prototype.body called on incompatible receiver").rawBits();
    }
    Value nullBody = getHiddenProp(self, "__bronze_null_body");
    if (bronze_truthy(nullBody.rawBits()) != 0) return Value::fromNull().rawBits();
    Rooted<Value> streamVal{getHiddenProp(self, "__bronze_stream")};
    if (isReadableStreamValue(streamVal.get())) return streamVal.get().rawBits();
    Rooted<Value> rs{makeSingleChunkReadableStream(bytes.data(), bytes.size())};
    setOwnProp(self, "__bronze_stream", rs, /*enumerable=*/false);
    return rs.get().rawBits();
}

uint64_t consumeResponseBody(Rooted<Value>& self, ResponseConsumeMode mode, const char* methodName) {
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        std::string msg = std::string("Response.prototype.") + methodName +
                          " called on incompatible receiver";
        return makeRejectedResponseTypeError(msg.c_str()).rawBits();
    }
    Rooted<Value> usedKey{rtMakeString("bodyUsed")};
    if (bronze_truthy(bronze_elem_get(self.get().rawBits(), usedKey.get().rawBits())) != 0) {
        return makeRejectedResponseTypeError("Body has already been consumed").rawBits();
    }
    Rooted<Value> streamVal{getHiddenProp(self, "__bronze_stream")};
    if (isReadableStreamValue(streamVal.get())) {
        Rooted<Value> reader{Value::fromUndefined()};
        Value caught;
        if (rtTryCatch([&] {
                Rooted<Value> gk{rtMakeString("getReader")};
                Rooted<Value> gfn{
                    Value(bronze_elem_get(streamVal.get().rawBits(), gk.get().rawBits()))};
                reader.set(Value(bronze_dynamic_call(gfn.get().rawBits(),
                                                     streamVal.get().rawBits(), 0, nullptr)));
            }, caught)) {
            Rooted<Value> err{caught};
            Rooted<Value> p{rtNewPromise()};
            rtRejectPromise(p, err);
            return p.get().rawBits();
        }
        Rooted<Value> used{Value::fromBool(true)};
        setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);

        ObjectHeader* stObj = ObjectHeader::createWithInternalSlots(
            rtHeap(), rtArena(), rtNewRootShape(Value::fromNull()), PumpSlot::kCount);
        stObj->header.flags = HeapKind::Plain;
        Rooted<Value> st{Value::fromObject(stObj)};
        Rooted<Value> chunks{Value::fromObject(ArrayHeader::create(rtHeap(), 4))};
        Rooted<Value> outProm{rtNewPromise()};
        Rooted<Value> ctStr{rtMakeString(responseContentType(self))};
        st.get().asObject<ObjectHeader>()->setInternalSlot(PumpSlot::Reader, reader.get());
        st.get().asObject<ObjectHeader>()->setInternalSlot(PumpSlot::Chunks, chunks.get());
        st.get().asObject<ObjectHeader>()->setInternalSlot(PumpSlot::OutProm, outProm.get());
        st.get().asObject<ObjectHeader>()->setInternalSlot(
            PumpSlot::Mode, Value::fromDouble(static_cast<double>(static_cast<uint32_t>(mode))));
        st.get().asObject<ObjectHeader>()->setInternalSlot(PumpSlot::ContentType, ctStr.get());
        pumpResponseStream(st);
        return outProm.get().rawBits();
    }

    Rooted<Value> used{Value::fromBool(true)};
    setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);
    Rooted<Value> outProm{rtNewPromise()};
    settleConsumedBytes(outProm, bytes, mode, responseContentType(self));
    return outProm.get().rawBits();
}

uint64_t responseBytes(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    return consumeResponseBody(self, ResponseConsumeMode::Bytes, "bytes");
}

uint64_t responseArrayBuffer(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    return consumeResponseBody(self, ResponseConsumeMode::ArrayBuffer, "arrayBuffer");
}

uint64_t responseText(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    return consumeResponseBody(self, ResponseConsumeMode::Text, "text");
}

uint64_t responseJson(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    return consumeResponseBody(self, ResponseConsumeMode::Json, "json");
}

uint64_t responseBlob(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    return consumeResponseBody(self, ResponseConsumeMode::Blob, "blob");
}

uint64_t responseFormData(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    return consumeResponseBody(self, ResponseConsumeMode::FormData, "formData");
}

uint64_t responseClone(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    std::vector<uint8_t> bytes;
    if (!readInternalBytes(self, bytes)) {
        return rtThrowTypeError("Response.prototype.clone called on incompatible receiver")
            .rawBits();
    }
    Rooted<Value> usedKey{rtMakeString("bodyUsed")};
    if (bronze_truthy(bronze_elem_get(self.get().rawBits(), usedKey.get().rawBits())) != 0) {
        return rtThrowTypeError("Response body is already used").rawBits();
    }
    const bool nullBody = bronze_truthy(getHiddenProp(self, "__bronze_null_body").rawBits()) != 0;
    Rooted<Value> streamVal{getHiddenProp(self, "__bronze_stream")};
    Rooted<Value> clonedStream{Value::fromUndefined()};
    if (isReadableStreamValue(streamVal.get())) {
        Rooted<Value> teeKey{rtMakeString("tee")};
        Rooted<Value> teeFn{Value(bronze_elem_get(streamVal.get().rawBits(), teeKey.get().rawBits()))};
        if (!rtIsCallableValue(teeFn.get())) {
            return rtThrowTypeError("Cannot clone stream-backed Response").rawBits();
        }
        Rooted<Value> pair{Value(bronze_dynamic_call(teeFn.get().rawBits(),
                                                     streamVal.get().rawBits(), 0, nullptr))};
        Rooted<Value> b0{pair.get().asObject<ArrayHeader>()->getElem(0)};
        Rooted<Value> b1{pair.get().asObject<ArrayHeader>()->getElem(1)};
        setOwnProp(self, "__bronze_stream", b0, /*enumerable=*/false);
        clonedStream.set(b1.get());
    }
    Rooted<Value> sk{rtMakeString("status")};
    const int status = static_cast<int>(
        rtToNumber(Value(bronze_elem_get(self.get().rawBits(), sk.get().rawBits()))));
    Rooted<Value> stk{rtMakeString("statusText")};
    Rooted<Value> stv{rtValueToString(
        Value(bronze_elem_get(self.get().rawBits(), stk.get().rawBits())))};
    Rooted<Value> tk{rtMakeString("type")};
    Rooted<Value> tv{rtValueToString(
        Value(bronze_elem_get(self.get().rawBits(), tk.get().rawBits())))};
    Rooted<Value> uk{rtMakeString("url")};
    Rooted<Value> uv{rtValueToString(
        Value(bronze_elem_get(self.get().rawBits(), uk.get().rawBits())))};
    Rooted<Value> hk{rtMakeString("headers")};
    Rooted<Value> srcHeaders{Value(bronze_elem_get(self.get().rawBits(), hk.get().rawBits()))};
    Rooted<Value> clonedHeaders{createHeadersFromInit(srcHeaders.get())};
    ObjectHeader* inst = ObjectHeader::create(
        rtHeap(), rtArena(), webBuiltins().responseCtor.asObject<FunctionHeader>()->instance_shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> copy{Value::fromObject(inst)};
    initResponseFields(copy, bytes, clonedStream, nullBody, status,
                       rtUtf8Chars(stv.get().asString<StringHeader>()), clonedHeaders,
                       rtUtf8Chars(tv.get().asString<StringHeader>()).c_str(),
                       rtUtf8Chars(uv.get().asString<StringHeader>()).c_str());
    return copy.get().rawBits();
}

uint64_t responseStaticError(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    ObjectHeader* inst = ObjectHeader::create(
        rtHeap(), rtArena(), webBuiltins().responseCtor.asObject<FunctionHeader>()->instance_shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> headersVal{createHeadersFromInit(Value::fromUndefined())};
    Rooted<Value> noStream{Value::fromUndefined()};
    std::vector<uint8_t> empty;
    initResponseFields(self, empty, noStream, /*nullBody=*/true, 0, "", headersVal, "error", "");
    return self.get().rawBits();
}

uint64_t responseStaticRedirect(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Response.redirect requires url argument").rawBits();
    Rooted<Value> urlStr{rtValueToString(args[0])};
    RootedBlock urlArgs(1);
    urlArgs.set(0, urlStr.get());
    Rooted<Value> parsedUrl{
        Value(bronze_construct(webBuiltins().urlCtor.rawBits(), 1, urlArgs.data()))};
    Rooted<Value> hrefKey{rtMakeString("href")};
    Rooted<Value> hrefVal{
        rtValueToString(Value(bronze_elem_get(parsedUrl.get().rawBits(), hrefKey.get().rawBits())))};
    int status = 302;
    if (argc >= 2 && !args[1].isUndefined()) {
        const double d = rtToNumber(args[1]);
        status = std::isfinite(d) ? static_cast<int>(std::trunc(d)) : -1;
    }
    if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
        return rtThrowRangeError("Response.redirect: invalid redirect status code").rawBits();
    }
    Rooted<Value> headersVal{createHeadersFromInit(Value::fromUndefined())};
    Rooted<Value> setKey{rtMakeString("set")};
    Rooted<Value> setFn{Value(bronze_elem_get(headersVal.get().rawBits(), setKey.get().rawBits()))};
    if (rtIsCallableValue(setFn.get())) {
        RootedBlock setArgs(2);
        setArgs.set(0, rtMakeString("location"));
        setArgs.set(1, hrefVal.get());
        bronze_dynamic_call(setFn.get().rawBits(), headersVal.get().rawBits(), 2, setArgs.data());
    }
    ObjectHeader* inst = ObjectHeader::create(
        rtHeap(), rtArena(), webBuiltins().responseCtor.asObject<FunctionHeader>()->instance_shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    Rooted<Value> noStream{Value::fromUndefined()};
    std::vector<uint8_t> empty;
    initResponseFields(self, empty, noStream, /*nullBody=*/true, status, "", headersVal);
    return self.get().rawBits();
}

}  // namespace

Value createBlobInstanceWithBytes(const std::vector<uint8_t>& bytes, const std::string& type) {
    return createBlobInstance(bytes, type);
}

void initBlobAndResponseBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("Blob", blobCtorImpl, 0, w.blobCtor, w.blobProto);
    {
        Rooted<Value> proto{w.blobProto};
        setProtoMethod(proto, "slice", blobSlice, 3, 0);
        setProtoMethod(proto, "bytes", blobBytes, 0, 0);
        setProtoMethod(proto, "arrayBuffer", blobArrayBuffer, 0, 0);
        setProtoMethod(proto, "text", blobText, 0, 0);
        setProtoMethod(proto, "stream", blobStream, 0, 0);
        w.blobProto = proto.get();
    }

    buildWebClass("Response", responseCtorImpl, 0, w.responseCtor, w.responseProto);
    {
        Rooted<Value> proto{w.responseProto};
        setProtoGetter(proto, "body", responseGetBody);
        setProtoMethod(proto, "bytes", responseBytes, 0, 0);
        setProtoMethod(proto, "arrayBuffer", responseArrayBuffer, 0, 0);
        setProtoMethod(proto, "text", responseText, 0, 0);
        setProtoMethod(proto, "json", responseJson, 0, 0);
        setProtoMethod(proto, "blob", responseBlob, 0, 0);
        setProtoMethod(proto, "formData", responseFormData, 0, 0);
        setProtoMethod(proto, "clone", responseClone, 0, 0);
        w.responseProto = proto.get();
    }
    {
        Rooted<Value> ctorRoot{w.responseCtor};
        setCtorStaticMethod(ctorRoot, "json", responseStaticJson, 2, 1);
        setCtorStaticMethod(ctorRoot, "error", responseStaticError, 0, 0);
        setCtorStaticMethod(ctorRoot, "redirect", responseStaticRedirect, 2, 1);
        w.responseCtor = ctorRoot.get();
    }
}

}  // namespace bronze::runtime::web_detail
