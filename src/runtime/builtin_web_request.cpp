#include "runtime/builtin_web_internal.h"

#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

namespace {

constexpr double kBrandRequest = 9007199254740955.0;

bool isRequestObj(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    Rooted<Value> obj{v};
    return getHiddenProp(obj, "__bronze_req_brand").rawBits() ==
           Value::fromDouble(kBrandRequest).rawBits();
}

std::string normalizeHttpMethod(const std::string& raw) {
    if (raw.empty()) rtThrowTypeError("Request method must not be empty");
    for (unsigned char c : raw) {
        if (c <= 0x20u || c >= 0x7Fu || c == '(' || c == ')' || c == '<' || c == '>' || c == '@' ||
            c == ',' || c == ';' || c == ':' || c == '\\' || c == '"' || c == '/' || c == '[' ||
            c == ']' || c == '?' || c == '=' || c == '{' || c == '}') {
            rtThrowTypeError("Request method contains invalid token character");
        }
    }
    std::string up = raw;
    for (char& c : up) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - ('a' - 'A'));
    }
    if (up == "CONNECT" || up == "TRACE" || up == "TRACK") {
        rtThrowTypeError("Request method is forbidden");
    }
    if (up == "DELETE" || up == "GET" || up == "HEAD" || up == "OPTIONS" || up == "POST" ||
        up == "PUT") {
        return up;
    }
    return raw;
}

bool isUrlSearchParamsObj(Value v) noexcept {
    if (!v.isObject() || v.asObject<HeapObjectHeader>()->flags != HeapKind::Plain) return false;
    const auto* hdr = v.asObject<ObjectHeader>();
    if (!hdr->shape || !hdr->shape->root) return false;
    return hdr->shape->root->prototype.rawBits() == webBuiltins().urlSearchParamsProto.rawBits();
}

void maybeSetDefaultContentType(Rooted<Value>& headersVal, const std::string& ct) {
    if (ct.empty()) return;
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
        if (rtIsCallableValue(setFn.get())) {
            RootedBlock setArgs(2);
            setArgs.set(0, ctKey.get());
            setArgs.set(1, rtMakeString(ct));
            bronze_dynamic_call(setFn.get().rawBits(), headersVal.get().rawBits(), 2,
                                setArgs.data());
        }
    }
}

void initRequestProps(Rooted<Value>& self, const std::string& method, const std::string& url,
                      Rooted<Value>& headers, Rooted<Value>& signal,
                      const std::vector<uint8_t>& bytes, Rooted<Value>& streamVal, bool nullBody,
                      const std::string& destination, const std::string& referrer,
                      const std::string& referrerPolicy, const std::string& mode,
                      const std::string& credentials, const std::string& cache,
                      const std::string& redirect, const std::string& integrity, bool keepalive) {
    Rooted<Value> brand{Value::fromDouble(kBrandRequest)};
    Rooted<Value> backing{makeUint8Array(bytes.data(), bytes.size())};
    Rooted<Value> nbVal{Value::fromBool(nullBody)};
    Rooted<Value> usedVal{Value::fromBool(false)};
    Rooted<Value> mVal{rtMakeString(method)};
    Rooted<Value> uVal{rtMakeString(url)};
    Rooted<Value> destVal{rtMakeString(destination)};
    Rooted<Value> refVal{rtMakeString(referrer)};
    Rooted<Value> rpVal{rtMakeString(referrerPolicy)};
    Rooted<Value> modeVal{rtMakeString(mode)};
    Rooted<Value> credVal{rtMakeString(credentials)};
    Rooted<Value> cacheVal{rtMakeString(cache)};
    Rooted<Value> redirVal{rtMakeString(redirect)};
    Rooted<Value> intVal{rtMakeString(integrity)};
    Rooted<Value> kaVal{Value::fromBool(keepalive)};

    setOwnProp(self, "__bronze_req_brand", brand, /*enumerable=*/false);
    setOwnProp(self, "__bronze_bytes", backing, /*enumerable=*/false);
    setOwnProp(self, "__bronze_stream", streamVal, /*enumerable=*/false);
    setOwnProp(self, "__bronze_null_body", nbVal, /*enumerable=*/false);
    setOwnProp(self, "method", mVal, /*enumerable=*/true);
    setOwnProp(self, "url", uVal, /*enumerable=*/true);
    setOwnProp(self, "headers", headers, /*enumerable=*/true);
    setOwnProp(self, "signal", signal, /*enumerable=*/true);
    setOwnProp(self, "destination", destVal, /*enumerable=*/true);
    setOwnProp(self, "referrer", refVal, /*enumerable=*/true);
    setOwnProp(self, "referrerPolicy", rpVal, /*enumerable=*/true);
    setOwnProp(self, "mode", modeVal, /*enumerable=*/true);
    setOwnProp(self, "credentials", credVal, /*enumerable=*/true);
    setOwnProp(self, "cache", cacheVal, /*enumerable=*/true);
    setOwnProp(self, "redirect", redirVal, /*enumerable=*/true);
    setOwnProp(self, "integrity", intVal, /*enumerable=*/true);
    setOwnProp(self, "keepalive", kaVal, /*enumerable=*/true);
    setOwnProp(self, "bodyUsed", usedVal, /*enumerable=*/true);
}

uint64_t requestCtorImpl(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    RootedArgs args{argc, argv};
    if (argc < 1) return rtThrowTypeError("Request constructor requires 1 argument").rawBits();

    std::string method = "GET";
    std::string url;
    std::string destination;
    std::string referrer = "about:client";
    std::string referrerPolicy;
    std::string mode = "cors";
    std::string credentials = "same-origin";
    std::string cache = "default";
    std::string redirect = "follow";
    std::string integrity;
    bool keepalive = false;

    Rooted<Value> headersInit{Value::fromUndefined()};
    Rooted<Value> signalVal{Value::fromUndefined()};
    std::vector<uint8_t> bytes;
    Rooted<Value> streamVal{Value::fromUndefined()};
    bool nullBody = true;
    std::string autoCt;

    auto readStrField = [](Rooted<Value>& obj, const char* k, std::string& dst) {
        Rooted<Value> pk{rtMakeString(k)};
        Value v(bronze_elem_get(obj.get().rawBits(), pk.get().rawBits()));
        if (!v.isUndefined()) {
            Rooted<Value> s{rtValueToString(v)};
            dst = rtUtf8Chars(s.get().asString<StringHeader>());
        }
    };

    Rooted<Value> input{args[0]};
    if (isRequestObj(input.get())) {
        readStrField(input, "method", method);
        readStrField(input, "url", url);
        readStrField(input, "destination", destination);
        readStrField(input, "referrer", referrer);
        readStrField(input, "referrerPolicy", referrerPolicy);
        readStrField(input, "mode", mode);
        readStrField(input, "credentials", credentials);
        readStrField(input, "cache", cache);
        readStrField(input, "redirect", redirect);
        readStrField(input, "integrity", integrity);
        {
            Rooted<Value> kk{rtMakeString("keepalive")};
            keepalive = bronze_truthy(bronze_elem_get(input.get().rawBits(), kk.get().rawBits())) != 0;
        }
        {
            Rooted<Value> hk{rtMakeString("headers")};
            headersInit.set(Value(bronze_elem_get(input.get().rawBits(), hk.get().rawBits())));
        }
        {
            Rooted<Value> sk{rtMakeString("signal")};
            signalVal.set(Value(bronze_elem_get(input.get().rawBits(), sk.get().rawBits())));
        }
        const bool srcNullBody =
            bronze_truthy(getHiddenProp(input, "__bronze_null_body").rawBits()) != 0;
        const bool hasInitBody =
            argc >= 2 && args[1].isObject() &&
            !Value(bronze_elem_get(args[1].rawBits(), rtMakeString("body").rawBits())).isUndefined();
        if (!srcNullBody && !hasInitBody) {
            Rooted<Value> uk{rtMakeString("bodyUsed")};
            if (bronze_truthy(bronze_elem_get(input.get().rawBits(), uk.get().rawBits())) != 0) {
                return rtThrowTypeError("Cannot construct Request from a used Request").rawBits();
            }
            nullBody = false;
            Rooted<Value> srcStream{getHiddenProp(input, "__bronze_stream")};
            if (isReadableStreamValue(srcStream.get())) {
                streamVal.set(srcStream.get());
            } else {
                readInternalBytes(input, bytes);
            }
            Rooted<Value> used{Value::fromBool(true)};
            setOwnProp(input, "bodyUsed", used, /*enumerable=*/true);
        }
    } else {
        Rooted<Value> urlStr{rtValueToString(input.get())};
        RootedBlock uargs(1);
        uargs.set(0, urlStr.get());
        Rooted<Value> parsed{
            Value(bronze_construct(webBuiltins().urlCtor.rawBits(), 1, uargs.data()))};
        Rooted<Value> hrefKey{rtMakeString("href")};
        Rooted<Value> hrefVal{
            rtValueToString(Value(bronze_elem_get(parsed.get().rawBits(), hrefKey.get().rawBits())))};
        url = rtUtf8Chars(hrefVal.get().asString<StringHeader>());
    }

    if (argc >= 2 && args[1].isObject()) {
        Rooted<Value> init{args[1]};
        readStrField(init, "method", method);
        readStrField(init, "referrer", referrer);
        readStrField(init, "referrerPolicy", referrerPolicy);
        readStrField(init, "mode", mode);
        readStrField(init, "credentials", credentials);
        readStrField(init, "cache", cache);
        readStrField(init, "redirect", redirect);
        readStrField(init, "integrity", integrity);
        {
            Rooted<Value> kk{rtMakeString("keepalive")};
            Value kv(bronze_elem_get(init.get().rawBits(), kk.get().rawBits()));
            if (!kv.isUndefined()) keepalive = bronze_truthy(kv.rawBits()) != 0;
        }
        {
            Rooted<Value> hk{rtMakeString("headers")};
            Value hv(bronze_elem_get(init.get().rawBits(), hk.get().rawBits()));
            if (!hv.isUndefined()) headersInit.set(hv);
        }
        {
            Rooted<Value> sk{rtMakeString("signal")};
            Value sv(bronze_elem_get(init.get().rawBits(), sk.get().rawBits()));
            if (!sv.isUndefined()) {
                if (!sv.isNull() && !isAbortSignalValue(sv)) {
                    return rtThrowTypeError("Request init.signal must be an AbortSignal or null")
                        .rawBits();
                }
                signalVal.set(sv);
            }
        }
        {
            Rooted<Value> bk{rtMakeString("body")};
            Rooted<Value> bv{Value(bronze_elem_get(init.get().rawBits(), bk.get().rawBits()))};
            if (!bv.get().isUndefined()) {
                bytes.clear();
                streamVal.set(Value::fromUndefined());
                if (bv.get().isNull()) {
                    nullBody = true;
                } else {
                    nullBody = false;
                    if (isReadableStreamValue(bv.get())) {
                        streamVal.set(bv.get());
                    } else if (isFormDataObject(bv.get())) {
                        serializeFormDataBody(bv, bytes, autoCt);
                    } else if (isUrlSearchParamsObj(bv.get())) {
                        Rooted<Value> s{rtValueToString(bv.get())};
                        appendUtf8FromString(s.get().asString<StringHeader>(), bytes);
                        autoCt = "application/x-www-form-urlencoded;charset=UTF-8";
                    } else if (readInternalBytes(bv, bytes)) {
                        Rooted<Value> tk{rtMakeString("type")};
                        Value tv(bronze_elem_get(bv.get().rawBits(), tk.get().rawBits()));
                        if (tv.isString()) autoCt = rtUtf8Chars(tv.asString<StringHeader>());
                    } else if (!appendBufferSource(bv.get(), bytes)) {
                        Rooted<Value> s{rtValueToString(bv.get())};
                        appendUtf8FromString(s.get().asString<StringHeader>(), bytes);
                        autoCt = "text/plain;charset=UTF-8";
                    }
                }
            }
        }
    }

    method = normalizeHttpMethod(method);
    if (!nullBody && (method == "GET" || method == "HEAD")) {
        return rtThrowTypeError("Request with GET/HEAD method cannot have body").rawBits();
    }

    Rooted<Value> headersVal{createHeadersFromInit(headersInit.get())};
    maybeSetDefaultContentType(headersVal, autoCt);

    if (!isAbortSignalValue(signalVal.get())) {
        signalVal.set(createAbortSignalInstance());
    }

    Shape* shape = subclassShapeOr(thisBits, webBuiltins().requestCtor);
    ObjectHeader* inst = ObjectHeader::create(rtHeap(), rtArena(), shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> self{Value::fromObject(inst)};
    initRequestProps(self, method, url, headersVal, signalVal, bytes, streamVal, nullBody,
                     destination, referrer, referrerPolicy, mode, credentials, cache, redirect,
                     integrity, keepalive);
    return self.get().rawBits();
}

uint64_t requestGetBody(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (!isRequestObj(self.get())) {
        return rtThrowTypeError("Request.prototype.body called on incompatible receiver").rawBits();
    }
    if (bronze_truthy(getHiddenProp(self, "__bronze_null_body").rawBits()) != 0) {
        return Value::fromNull().rawBits();
    }
    Rooted<Value> streamVal{getHiddenProp(self, "__bronze_stream")};
    if (isReadableStreamValue(streamVal.get())) return streamVal.get().rawBits();
    std::vector<uint8_t> bytes;
    readInternalBytes(self, bytes);
    Rooted<Value> rs{makeSingleChunkReadableStream(bytes.data(), bytes.size())};
    setOwnProp(self, "__bronze_stream", rs, /*enumerable=*/false);
    return rs.get().rawBits();
}

uint64_t consumeRequestBody(Rooted<Value>& self, const char* methodName) {
    auto rejectTe = [](const char* msg) -> uint64_t {
        Rooted<Value> err{rtNewErrorValue(ErrorKind::TypeError, msg)};
        Rooted<Value> p{rtNewPromise()};
        rtRejectPromise(p, err);
        return p.get().rawBits();
    };
    if (!isRequestObj(self.get())) {
        std::string msg = std::string("Request.prototype.") + methodName + " called on incompatible receiver";
        return rejectTe(msg.c_str());
    }
    Rooted<Value> uk{rtMakeString("bodyUsed")};
    if (bronze_truthy(bronze_elem_get(self.get().rawBits(), uk.get().rawBits())) != 0) {
        return rejectTe("Body has already been consumed");
    }
    // Delegate stream-backed or byte-backed bodies through a fresh internal Response for exact parity.
    Rooted<Value> streamVal{getHiddenProp(self, "__bronze_stream")};
    Rooted<Value> bodyArg{Value::fromNull()};
    if (bronze_truthy(getHiddenProp(self, "__bronze_null_body").rawBits()) == 0) {
        if (isReadableStreamValue(streamVal.get())) {
            bodyArg.set(streamVal.get());
        } else {
            std::vector<uint8_t> bytes;
            readInternalBytes(self, bytes);
            bodyArg.set(makeUint8Array(bytes.data(), bytes.size()));
        }
    }
    Rooted<Value> used{Value::fromBool(true)};
    setOwnProp(self, "bodyUsed", used, /*enumerable=*/true);

    Rooted<Value> initObj{Value(bronze_create_object())};
    Rooted<Value> hk{rtMakeString("headers")};
    Rooted<Value> hdrs{Value(bronze_elem_get(self.get().rawBits(), hk.get().rawBits()))};
    setOwnProp(initObj, "headers", hdrs, /*enumerable=*/true);
    RootedBlock rargs(2);
    rargs.set(0, bodyArg.get());
    rargs.set(1, initObj.get());
    Rooted<Value> tmpResp{
        Value(bronze_construct(webBuiltins().responseCtor.rawBits(), 2, rargs.data()))};
    Rooted<Value> mk{rtMakeString(methodName)};
    Rooted<Value> mfn{Value(bronze_elem_get(tmpResp.get().rawBits(), mk.get().rawBits()))};
    return bronze_dynamic_call(mfn.get().rawBits(), tmpResp.get().rawBits(), 0, nullptr);
}

uint64_t reqBytes(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return consumeRequestBody(s, "bytes");
}
uint64_t reqArrayBuffer(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return consumeRequestBody(s, "arrayBuffer");
}
uint64_t reqText(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return consumeRequestBody(s, "text");
}
uint64_t reqJson(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return consumeRequestBody(s, "json");
}
uint64_t reqBlob(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return consumeRequestBody(s, "blob");
}
uint64_t reqFormData(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> s{Value(t)};
    return consumeRequestBody(s, "formData");
}

uint64_t reqClone(uint64_t, uint64_t t, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(t)};
    if (!isRequestObj(self.get())) {
        return rtThrowTypeError("Request.prototype.clone called on incompatible receiver").rawBits();
    }
    Rooted<Value> uk{rtMakeString("bodyUsed")};
    if (bronze_truthy(bronze_elem_get(self.get().rawBits(), uk.get().rawBits())) != 0) {
        return rtThrowTypeError("Request body is already used").rawBits();
    }
    const bool nullBody = bronze_truthy(getHiddenProp(self, "__bronze_null_body").rawBits()) != 0;
    std::vector<uint8_t> bytes;
    readInternalBytes(self, bytes);
    Rooted<Value> streamVal{getHiddenProp(self, "__bronze_stream")};
    Rooted<Value> clonedStream{Value::fromUndefined()};
    if (isReadableStreamValue(streamVal.get())) {
        Rooted<Value> tk{rtMakeString("tee")};
        Rooted<Value> tfn{Value(bronze_elem_get(streamVal.get().rawBits(), tk.get().rawBits()))};
        Rooted<Value> pair{Value(bronze_dynamic_call(tfn.get().rawBits(),
                                                     streamVal.get().rawBits(), 0, nullptr))};
        Rooted<Value> b0{pair.get().asObject<ArrayHeader>()->getElem(0)};
        Rooted<Value> b1{pair.get().asObject<ArrayHeader>()->getElem(1)};
        setOwnProp(self, "__bronze_stream", b0, /*enumerable=*/false);
        clonedStream.set(b1.get());
    }
    auto getStr = [&](const char* k) -> std::string {
        Rooted<Value> pk{rtMakeString(k)};
        Rooted<Value> s{rtValueToString(
            Value(bronze_elem_get(self.get().rawBits(), pk.get().rawBits())))};
        return rtUtf8Chars(s.get().asString<StringHeader>());
    };
    Rooted<Value> hk{rtMakeString("headers")};
    Rooted<Value> srcHeaders{Value(bronze_elem_get(self.get().rawBits(), hk.get().rawBits()))};
    Rooted<Value> clonedHeaders{createHeadersFromInit(srcHeaders.get())};
    Rooted<Value> sk{rtMakeString("signal")};
    Rooted<Value> sigVal{Value(bronze_elem_get(self.get().rawBits(), sk.get().rawBits()))};
    Rooted<Value> kak{rtMakeString("keepalive")};
    const bool keepalive =
        bronze_truthy(bronze_elem_get(self.get().rawBits(), kak.get().rawBits())) != 0;

    ObjectHeader* inst = ObjectHeader::create(
        rtHeap(), rtArena(), webBuiltins().requestCtor.asObject<FunctionHeader>()->instance_shape);
    inst->header.flags = HeapKind::Plain;
    Rooted<Value> copy{Value::fromObject(inst)};
    initRequestProps(copy, getStr("method"), getStr("url"), clonedHeaders, sigVal, bytes,
                     clonedStream, nullBody, getStr("destination"), getStr("referrer"),
                     getStr("referrerPolicy"), getStr("mode"), getStr("credentials"),
                     getStr("cache"), getStr("redirect"), getStr("integrity"), keepalive);
    return copy.get().rawBits();
}

}  // namespace

void initRequestBuiltins() {
    auto& w = webBuiltins();
    buildWebClass("Request", requestCtorImpl, 1, w.requestCtor, w.requestProto);
    {
        Rooted<Value> proto{w.requestProto};
        setProtoGetter(proto, "body", requestGetBody);
        setProtoMethod(proto, "bytes", reqBytes, 0, 0);
        setProtoMethod(proto, "arrayBuffer", reqArrayBuffer, 0, 0);
        setProtoMethod(proto, "text", reqText, 0, 0);
        setProtoMethod(proto, "json", reqJson, 0, 0);
        setProtoMethod(proto, "blob", reqBlob, 0, 0);
        setProtoMethod(proto, "formData", reqFormData, 0, 0);
        setProtoMethod(proto, "clone", reqClone, 0, 0);
        w.requestProto = proto.get();
    }
}

}  // namespace bronze::runtime::web_detail
