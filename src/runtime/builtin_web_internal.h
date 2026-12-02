#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/gc.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

struct WebBuiltins {
    Value btoaFn = Value::fromUndefined();
    Value atobFn = Value::fromUndefined();
    Value queueMicrotaskFn = Value::fromUndefined();
    Value domExceptionCtor = Value::fromUndefined();
    Value domExceptionProto = Value::fromUndefined();
    Value textEncoderCtor = Value::fromUndefined();
    Value textEncoderProto = Value::fromUndefined();
    Value textDecoderCtor = Value::fromUndefined();
    Value textDecoderProto = Value::fromUndefined();
    Value blobCtor = Value::fromUndefined();
    Value blobProto = Value::fromUndefined();
    Value responseCtor = Value::fromUndefined();
    Value responseProto = Value::fromUndefined();
    Value abortSignalCtor = Value::fromUndefined();
    Value abortSignalProto = Value::fromUndefined();
    Value abortControllerCtor = Value::fromUndefined();
    Value abortControllerProto = Value::fromUndefined();
    Value structuredCloneFn = Value::fromUndefined();
    Value readableStreamCtor = Value::fromUndefined();
    Value readableStreamProto = Value::fromUndefined();
    Value readableStreamDefaultControllerProto = Value::fromUndefined();
    Value readableStreamDefaultReaderProto = Value::fromUndefined();
};

WebBuiltins& webBuiltins();

void setOwnProp(Rooted<Value>& obj, const char* name, Rooted<Value>& val, bool enumerable);
Value getHiddenProp(Rooted<Value>& obj, const char* name);
void setProtoMethod(Rooted<Value>& proto, const char* name, bronze_fn_code code, uint32_t arity,
                    uint32_t length);
void setProtoGetter(Rooted<Value>& proto, const char* name, bronze_fn_code getterCode);
void buildWebClass(const char* name, bronze_fn_code ctorCode, uint32_t ctorLength,
                   Value& ctorSlot, Value& protoSlot, Value parentProto = Value::fromUndefined());
Value makeDomException(const char* message, const char* name);

void encodeCodePointUtf8(uint32_t cp, std::vector<uint8_t>& out);
void appendUtf8FromString(const StringHeader* s, std::vector<uint8_t>& out);
Value decodeUtf8ToString(const uint8_t* data, size_t len, bool fatal, bool ignoreBOM);
bool appendBufferSource(Value v, std::vector<uint8_t>& out);
Value makeUint8Array(const uint8_t* data, size_t len);
Value makeArrayBuffer(const uint8_t* data, size_t len);
bool readInternalBytes(Rooted<Value>& obj, std::vector<uint8_t>& out);

void initBlobAndResponseBuiltins();
void initAbortAndCloneBuiltins();
void initStreamsBuiltins();

}  // namespace bronze::runtime::web_detail
