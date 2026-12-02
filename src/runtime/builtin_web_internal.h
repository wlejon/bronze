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
    Value writableStreamCtor = Value::fromUndefined();
    Value writableStreamProto = Value::fromUndefined();
    Value writableStreamDefaultWriterCtor = Value::fromUndefined();
    Value writableStreamDefaultWriterProto = Value::fromUndefined();
    Value writableStreamDefaultControllerCtor = Value::fromUndefined();
    Value writableStreamDefaultControllerProto = Value::fromUndefined();
    Value transformStreamCtor = Value::fromUndefined();
    Value transformStreamProto = Value::fromUndefined();
    Value transformStreamDefaultControllerCtor = Value::fromUndefined();
    Value transformStreamDefaultControllerProto = Value::fromUndefined();
    Value compressionStreamCtor = Value::fromUndefined();
    Value compressionStreamProto = Value::fromUndefined();
    Value decompressionStreamCtor = Value::fromUndefined();
    Value decompressionStreamProto = Value::fromUndefined();
    Value urlSearchParamsCtor = Value::fromUndefined();
    Value urlSearchParamsProto = Value::fromUndefined();
    Value urlCtor = Value::fromUndefined();
    Value urlProto = Value::fromUndefined();
    Value eventCtor = Value::fromUndefined();
    Value eventProto = Value::fromUndefined();
    Value customEventCtor = Value::fromUndefined();
    Value customEventProto = Value::fromUndefined();
    Value eventTargetCtor = Value::fromUndefined();
    Value eventTargetProto = Value::fromUndefined();
    Value messageEventCtor = Value::fromUndefined();
    Value messageEventProto = Value::fromUndefined();
    Value messagePortCtor = Value::fromUndefined();
    Value messagePortProto = Value::fromUndefined();
    Value messageChannelCtor = Value::fromUndefined();
    Value messageChannelProto = Value::fromUndefined();
    Value headersCtor = Value::fromUndefined();
    Value headersProto = Value::fromUndefined();
    Value cryptoCtor = Value::fromUndefined();
    Value cryptoProto = Value::fromUndefined();
    Value cryptoObj = Value::fromUndefined();
    Value subtleCryptoCtor = Value::fromUndefined();
    Value subtleCryptoProto = Value::fromUndefined();
    Value subtleCryptoObj = Value::fromUndefined();
    Value cryptoKeyCtor = Value::fromUndefined();
    Value cryptoKeyProto = Value::fromUndefined();
    Value webPairIterProto = Value::fromUndefined();
};

inline constexpr double kBrandMessageEvent = 9007199254740950.0;
inline constexpr double kBrandMessagePort = 9007199254740951.0;

WebBuiltins& webBuiltins();

void setOwnProp(Rooted<Value>& obj, const char* name, Rooted<Value>& val, bool enumerable);
Value getHiddenProp(Rooted<Value>& obj, const char* name);
void setProtoMethod(Rooted<Value>& proto, const char* name, bronze_fn_code code, uint32_t arity,
                    uint32_t length);
void setProtoGetter(Rooted<Value>& proto, const char* name, bronze_fn_code getterCode);
void setProtoAccessor(Rooted<Value>& proto, const char* name, bronze_fn_code getterCode,
                      bronze_fn_code setterCode);
void setProtoSymbolMethod(Rooted<Value>& proto, Value sym, bronze_fn_code code, uint32_t arity,
                          const char* name, uint32_t length);
void setCtorStaticMethod(Rooted<Value>& ctor, const char* name, bronze_fn_code code,
                         uint32_t arity, uint32_t length);
Value makeWebArrayIterator(Rooted<Value>& itemsArray);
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

Value createHeadersFromInit(Value initVal);
Value createLinkedUrlSearchParams(Rooted<Value>& linkedUrl, std::string_view initialQuery);
void resetLinkedUrlSearchParams(Rooted<Value>& usp, std::string_view query);
void syncUrlSearchFromParams(Rooted<Value>& urlObj, std::string_view serializedQuery);

bool isReadableStreamValue(Value v) noexcept;
bool isWritableStreamValue(Value v) noexcept;
uint64_t rsPipeTo(uint64_t, uint64_t, uint32_t, const uint64_t*);
uint64_t rsPipeThrough(uint64_t, uint64_t, uint32_t, const uint64_t*);
Value makeSingleChunkReadableStream(const uint8_t* data, size_t len);
Value createTransformStreamInstance(Rooted<Value>& transformer, Rooted<Value>& writableStrategy,
                                    Rooted<Value>& readableStrategy);

bool fillCsprngBytes(uint8_t* dst, size_t len);

bool isMessagePortValue(Value v) noexcept;
bool isMessagePortNeutered(Value v) noexcept;
Value createDetachedMessagePort();
void completeMessagePortTransfer(Rooted<Value>& srcPort, Rooted<Value>& dstPort);
Value structuredCloneWithTransfer(Rooted<Value>& input, Rooted<Value>& transferVal,
                                  Value forbidden1, Value forbidden2,
                                  Rooted<Value>& outTransferredPorts);

void initBlobAndResponseBuiltins();
void initAbortAndCloneBuiltins();
void initStreamsBuiltins();
void initWritableBuiltins();
void initTransformBuiltins();
void initCompressionBuiltins();
void initUrlParamsBuiltin();
void initUrlBuiltins();
void initEventBuiltins();
void initMessagingBuiltins();
void initCryptoAndHeadersBuiltins();
void initSubtleCryptoBuiltins();

}  // namespace bronze::runtime::web_detail
