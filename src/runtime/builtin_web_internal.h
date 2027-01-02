#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/exception.h"
#include "runtime/gc.h"
#include "runtime/profile.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

namespace bronze::runtime::web_detail {

enum class CryptoHashAlg : uint8_t;

struct WebBuiltins {
    Value btoaFn = Value::fromUndefined();
    Value atobFn = Value::fromUndefined();
    Value queueMicrotaskFn = Value::fromUndefined();
    Value setTimeoutFn = Value::fromUndefined();
    Value clearTimeoutFn = Value::fromUndefined();
    Value setIntervalFn = Value::fromUndefined();
    Value clearIntervalFn = Value::fromUndefined();
    Value domExceptionCtor = Value::fromUndefined();
    Value domExceptionProto = Value::fromUndefined();
    Value textEncoderCtor = Value::fromUndefined();
    Value textEncoderProto = Value::fromUndefined();
    Value textDecoderCtor = Value::fromUndefined();
    Value textDecoderProto = Value::fromUndefined();
    Value blobCtor = Value::fromUndefined();
    Value blobProto = Value::fromUndefined();
    Value fileCtor = Value::fromUndefined();
    Value fileProto = Value::fromUndefined();
    Value formDataCtor = Value::fromUndefined();
    Value formDataProto = Value::fromUndefined();
    Value requestCtor = Value::fromUndefined();
    Value requestProto = Value::fromUndefined();
    Value responseCtor = Value::fromUndefined();
    Value responseProto = Value::fromUndefined();
    Value abortSignalCtor = Value::fromUndefined();
    Value abortSignalProto = Value::fromUndefined();
    Value abortControllerCtor = Value::fromUndefined();
    Value abortControllerProto = Value::fromUndefined();
    Value structuredCloneFn = Value::fromUndefined();
    Value readableStreamCtor = Value::fromUndefined();
    Value readableStreamProto = Value::fromUndefined();
    Value readableStreamDefaultControllerCtor = Value::fromUndefined();
    Value readableStreamDefaultControllerProto = Value::fromUndefined();
    Value readableStreamDefaultReaderCtor = Value::fromUndefined();
    Value readableStreamDefaultReaderProto = Value::fromUndefined();
    Value textEncoderStreamCtor = Value::fromUndefined();
    Value textEncoderStreamProto = Value::fromUndefined();
    Value textDecoderStreamCtor = Value::fromUndefined();
    Value textDecoderStreamProto = Value::fromUndefined();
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
    Value urlPatternCtor = Value::fromUndefined();
    Value urlPatternProto = Value::fromUndefined();
    Value navigatorCtor = Value::fromUndefined();
    Value navigatorProto = Value::fromUndefined();
    Value navigatorObj = Value::fromUndefined();
    Value countQueuingStrategyCtor = Value::fromUndefined();
    Value countQueuingStrategyProto = Value::fromUndefined();
    Value byteLengthQueuingStrategyCtor = Value::fromUndefined();
    Value byteLengthQueuingStrategyProto = Value::fromUndefined();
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
    Value broadcastChannelCtor = Value::fromUndefined();
    Value broadcastChannelProto = Value::fromUndefined();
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

inline constexpr double kBrandAbortSignal = 9007199254740905.0;
inline constexpr double kBrandMessageEvent = 9007199254740950.0;
inline constexpr double kBrandMessagePort = 9007199254740951.0;
inline constexpr double kBrandBroadcastChannel = 9007199254740953.0;
inline constexpr size_t kMaxSubtleBitLength = 64ULL * 1024ULL * 1024ULL * 8ULL;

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
Shape* subclassShapeOr(uint64_t thisBits, Value baseCtor);
// `arity`: what a call with fewer arguments is padded to (`ctorLength` when not
// given). 0 for a constructor that tells a missing argument from `undefined`.
inline constexpr uint32_t kArityIsLength = UINT32_MAX;
void buildWebClass(const char* name, bronze_fn_code ctorCode, uint32_t ctorLength,
                   Value& ctorSlot, Value& protoSlot, Value parentProto = Value::fromUndefined(),
                   uint32_t arity = kArityIsLength);
Value makeDomException(const char* message, const char* name);

// The body of a constructor a program may not call (AbortSignal, Crypto,
// MessagePort, the stream controllers): throws "Illegal constructor". Each
// class's body passes its own name, which is what keeps it a code pointer of
// its own: natives are interned by code pointer, and MSVC's `/OPT:ICF` folds
// identical bodies into one address, which made MessagePort, Crypto and
// AbortSignal one function object (builtin_function.cpp says the same of
// %Function.prototype%).
inline uint64_t webIllegalConstructor(const char* className) {
    recordHelperCall(className);
    return rtThrowTypeError("Illegal constructor").rawBits();
}

// An event's flags. The first four are the State slot's own bits; the rest name
// slots an event keeps apart (eventStateBits gathers them all).
inline constexpr uint32_t kEventPassive = 1u << 0;        // in a passive listener
inline constexpr uint32_t kEventTrusted = 1u << 1;
inline constexpr uint32_t kEventDispatching = 1u << 2;
inline constexpr uint32_t kEventUninitialized = 1u << 3;  // createEvent's, before init*Event
inline constexpr uint32_t kEventBubbles = 1u << 4;
inline constexpr uint32_t kEventCancelable = 1u << 5;
inline constexpr uint32_t kEventComposed = 1u << 6;
inline constexpr uint32_t kEventCanceled = 1u << 7;       // defaultPrevented
inline constexpr uint32_t kEventStopped = 1u << 8;
inline constexpr uint32_t kEventStoppedNow = 1u << 9;     // stopImmediatePropagation

// The clock of `timeStamp` (event_hooks.h).
double eventNowMs();
// Gives a new event its own `isTrusted` accessor. ALLOCATES.
void defineEventIsTrusted(Rooted<Value>& ev);
bool isEventObj(Value v) noexcept;
// The five below take an event (isEventObj); all but the last allocate nothing.
uint32_t eventStateBits(Value ev) noexcept;
// Sets or clears any of `bits` but bubbles, cancelable and composed.
void setEventStateBits(Value ev, uint32_t bits, bool on) noexcept;
void setEventStepSlots(Value ev, Value target, Value currentTarget, double phase) noexcept;
Value eventTypeValue(Value ev) noexcept;
// An event on `proto` (Event.prototype when it is no object), with the
// bubbles, cancelable, composed, trusted and uninitialized flags of `bits`.
Value createEventInstance(Rooted<Value>& proto, Rooted<Value>& typeStr, uint32_t bits);

bool isEventTargetObj(Value v) noexcept;
void initEventTargetSlots(Rooted<Value>& obj, double brand);
// Dispatch `ev` at `target`. `handler`, the target's on<type> attribute when
// callable, runs first, as a listener: with the event's target, currentTarget
// and phase already set.
bool dispatchEventOnTarget(Rooted<Value>& target, Rooted<Value>& ev, Value handler = Value::fromUndefined());
Value createMessageEventInstance(Rooted<Value>& typeStr, Rooted<Value>& dataVal,
                                 Rooted<Value>& originStr, Rooted<Value>& lastEventIdStr,
                                 Rooted<Value>& sourceVal, Rooted<Value>& portsArr, bool bubbles,
                                 bool cancelable, bool composed);
Value createAbortSignalInstance();
void abortSignalTrigger(Rooted<Value>& sig, Rooted<Value>& reasonIn);
bool isAbortSignalValue(Value v) noexcept;
Value createBlobInstanceWithBytes(const std::vector<uint8_t>& bytes, const std::string& type);
bool isFormDataObject(Value v) noexcept;
bool serializeFormDataBody(Rooted<Value>& fd, std::vector<uint8_t>& outBytes,
                           std::string& outContentType);
bool parseFormDataBytes(const std::vector<uint8_t>& bytes, std::string_view contentType,
                        Rooted<Value>& outFd);
Value createStreamReaderForStream(Rooted<Value>& stream);

bool isSubtleCryptoValue(Value v) noexcept;
bool isCryptoKeyValue(Value v) noexcept;
Value subtleRejectTypeError(const char* msg);
Value subtleRejectDom(const char* msg, const char* domName);
bool subtleExtractAlgName(Value algVal, std::string& upperOut);
bool subtleParseHashAlg(Value v, CryptoHashAlg& algOut, const char*& canonName);
bool subtleReadUsagesList(Value usagesVal, std::vector<std::string>& out);
bool subtleUsagesAllowed(const std::vector<std::string>& usages, const char* const* allowed,
                         size_t allowedCount);
bool subtleKeyHasUsage(Rooted<Value>& key, const char* usage);
std::string subtleKeyAlgName(Rooted<Value>& key);
bool subtleReadKeyRawBytes(Rooted<Value>& key, std::vector<uint8_t>& out);
Value subtleMakeCryptoKeyObj(bool extractable, Rooted<Value>& algObj,
                             const std::vector<std::string>& usages, const uint8_t* raw,
                             size_t rawLen);
Value subtleMakeHmacKeyAlgObj(const char* hashName, size_t bitLen);
Value subtleMakeAesKeyAlgObj(const char* aesName, size_t bitLen);
Value importSubtleKdfKey(const std::string& fmt, const std::string& algUp, bool extractable,
                         const std::vector<std::string>& usages, const std::vector<uint8_t>& raw);
void installSubtleKdfMethods(Rooted<Value>& proto);

// subclassShapeOr for a constructor whose instance is built by a shared
// creator (URL, Headers, the streams), which takes no shape: the finished
// instance is given the subclass's prototype through [[SetPrototypeOf]]
// (builtin_web_events.cpp). ALLOCATES.
void webAdoptSubclassPrototype(Value ctor, Rooted<Value>& receiver, Rooted<Value>& instance);

// A constructor body whose instance comes from a shared creator, made
// subclassable: registered as `webSubclassable<urlCtorImpl, &WebBuiltins::urlCtor>`.
template <bronze_fn_code Body, Value WebBuiltins::*Ctor>
uint64_t webSubclassable(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> receiver{Value(thisBits)};
    Rooted<Value> instance{Value(Body(env, thisBits, argc, argv))};
    webAdoptSubclassPrototype(webBuiltins().*Ctor, receiver, instance);
    return instance.get().rawBits();
}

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
// The oldest message queued on a port, started or not; false when there is none.
bool receiveMessageOnPort(Rooted<Value>& port, Rooted<Value>& message);
Value createDetachedMessagePort();
void completeMessagePortTransfer(Rooted<Value>& srcPort, Rooted<Value>& dstPort);
Value structuredCloneWithTransfer(Rooted<Value>& input, Rooted<Value>& transferVal,
                                  Value forbidden1, Value forbidden2,
                                  Rooted<Value>& outTransferredPorts);
// The host's clone of an object of a class of its own, undefined for any other
// object (embed_clone.h, setHostClone). Null: there is no host to ask.
using HostClone = Value (*)(Value v);
void setHostClone(HostClone clone) noexcept;

void initBlobAndResponseBuiltins();
void initFileAndFormDataBuiltins();
void initRequestBuiltins();
void initAbortAndCloneBuiltins();
void initTimerAndBroadcastBuiltins();
void initStreamsBuiltins();
void initStreamsExtBuiltins();
void initWritableBuiltins();
void initTransformBuiltins();
void initCompressionBuiltins();
void initUrlParamsBuiltin();
void initUrlBuiltins();
void initUrlPatternBuiltins();
void initQueuingAndNavigatorBuiltins();
void initEventBuiltins();
void initMessagingBuiltins();
void initCryptoAndHeadersBuiltins();
void initSubtleCryptoBuiltins();

}  // namespace bronze::runtime::web_detail
