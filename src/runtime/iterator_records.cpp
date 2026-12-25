// The iterator protocol: the key `Symbol.iterator` denotes, the prototype chain
// every iterator object hangs from, and the two walks a for-of can take.
//
// Two walks live here and they are deliberately not two mechanisms. The FAST
// kinds — an array, a string, a typed array, a Map, a Set — step a cursor the
// runtime owns: no iterator object, no result object, no call into user code
// per element, which is what the index walk bought and what this must not give
// back. The PROTOCOL kind is the general answer: read `[Symbol.iterator]`, call it,
// call `next` until `done`, and call `return` if the loop is abandoned. A
// user-defined iterable is the whole reason it exists.
//
// Which one a value gets is decided ONCE, at open time, and recorded in the
// record — so the loop's step is a switch on an integer rather than a
// re-derivation per element.

#include <bit>
#include <cstddef>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/callee_text.h"
#include "runtime/array.h"
#include "runtime/async_generator.h"
#include "runtime/bigint.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/generator.h"
#include "runtime/iterator.h"
#include "runtime/iterator_internal.h"
#include "runtime/map.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/symbol.h"
#include "runtime/tls_block.h"
#include "runtime/typed_array.h"

namespace bronze {

static_assert(offsetof(IterRecordHeader, target) == BRONZE_ABI_ITER_TARGET_OFFSET);
static_assert(offsetof(IterRecordHeader, nextFn) == BRONZE_ABI_ITER_NEXTFN_OFFSET);
static_assert(offsetof(IterRecordHeader, current) == BRONZE_ABI_ITER_CURRENT_OFFSET);
static_assert(offsetof(IterRecordHeader, cursor) == BRONZE_ABI_ITER_CURSOR_OFFSET);
static_assert(offsetof(IterRecordHeader, kind) == BRONZE_ABI_ITER_KIND_OFFSET);
static_assert(offsetof(IterRecordHeader, done) == BRONZE_ABI_ITER_DONE_OFFSET);
static_assert(sizeof(IterRecordHeader) == BRONZE_ABI_ITER_RECORD_BYTES);
static_assert(IterRecordHeader::kFlags == BRONZE_ABI_OBJ_FLAGS_ITERATOR);
static_assert(IterRecordHeader::SetValues < IterRecordHeader::Protocol);
static_assert(IterRecordHeader::MapIterator > IterRecordHeader::Protocol);
static_assert(IterRecordHeader::ArrayIterator > IterRecordHeader::Protocol);
static_assert(IterRecordHeader::Protocol == 5);
static_assert(BRONZE_ABI_ITER_KIND_OWNED_LIMIT_BITS == 0x4014000000000000ull);  // 5.0
static_assert(std::bit_cast<uint64_t>(static_cast<double>(IterRecordHeader::MapEntries)) ==
              BRONZE_ABI_ITER_KIND_MAP_ENTRIES_BITS);
static_assert(std::bit_cast<uint64_t>(static_cast<double>(IterRecordHeader::MapIterator)) ==
              BRONZE_ABI_ITER_KIND_MAP_ITERATOR_BITS);

IterRecordHeader* IterRecordHeader::create(Heap& heap, uint32_t kind) {
    HeapObjectHeader* raw =
        heap.allocate(sizeof(IterRecordHeader) - sizeof(HeapObjectHeader), Tag::Object);
    auto* rec = reinterpret_cast<IterRecordHeader*>(raw);
    rec->header.flags = kFlags;
    rec->target = Value::fromUndefined();
    rec->nextFn = Value::fromUndefined();
    rec->current = Value::fromUndefined();
    rec->cursor = Value::fromDouble(0.0);
    rec->kind = Value::fromDouble(static_cast<double>(kind));
    rec->done = Value::fromBool(false);
    return rec;
}

}  // namespace bronze

namespace bronze::runtime {

namespace {

constexpr uint16_t kHighSurrogateFirst = 0xD800;
constexpr uint16_t kHighSurrogateLast = 0xDBFF;
constexpr uint16_t kLowSurrogateFirst = 0xDC00;
constexpr uint16_t kLowSurrogateLast = 0xDFFF;

bool isSurrogatePair(uint16_t high, uint16_t low) {
    return high >= kHighSurrogateFirst && high <= kHighSurrogateLast &&
           low >= kLowSurrogateFirst && low <= kLowSurrogateLast;
}

struct PlainIterCacheEntry {
    enum LenKind : uint8_t { Slow = 0, Absent = 1, OwnSlot = 2, ProtoSlot = 3 };
    const Shape* shape = nullptr;
    uint64_t epoch = 0;
    bool isArrayValues = false;
    LenKind lenKind = Slow;
    uint8_t lenDepth = 0;
    uint32_t lenSlot = 0;
};
constexpr uint32_t kPlainIterCacheSize = 64;
constinit thread_local PlainIterCacheEntry g_plainIterCache[kPlainIterCacheSize] = {};
constinit thread_local StringHeader* t_plainIterLenKey = nullptr;

StringHeader* plainIterLengthKey() {
    if (t_plainIterLenKey == nullptr) {
        t_plainIterLenKey = StringHeader::createLatin1InArena(rtArena(), "length", 6);
    }
    return t_plainIterLenKey;
}

const PlainIterCacheEntry* lookupPlainArrayLike(const ObjectHeader* obj) {
    if (!obj->isBarePlain() || obj->shape == nullptr || !obj->shape->readCacheable()) return nullptr;
    const Shape* sh = obj->shape;
    const uint64_t epoch = protoMutationEpoch();
    const uint32_t bucket = static_cast<uint32_t>(
        ((reinterpret_cast<uintptr_t>(sh) >> 4) * 0x9E3779B97F4A7C15ULL) >> 58);
    PlainIterCacheEntry& entry = g_plainIterCache[bucket];
    if (entry.shape == sh && entry.epoch == epoch) return &entry;

    const PropertyKey iterKey = PropertyKey::forSymbol(rtSymbolIterator());
    const PropertyKey lenKey = PropertyKey::forString(plainIterLengthKey());
    bool isArrayValues = false;
    bool foundIter = false;
    bool foundLen = false;
    bool chainOk = true;
    PlainIterCacheEntry::LenKind lenKind = PlainIterCacheEntry::Absent;
    uint8_t lenDepth = 0;
    uint32_t lenSlot = 0;

    const ObjectHeader* cur = obj;
    for (uint32_t depth = 0; depth <= 8; ++depth) {
        const Shape* cs = cur->shape;
        if (!cur->isBarePlain() || cs == nullptr || !cs->readCacheable() ||
            (depth > 0 && !cs->used_as_prototype)) {
            chainOk = false;
            break;
        }
        PropertyInfo info;
        if (!foundIter && cs->lookupProperty(iterKey, info)) {
            foundIter = true;
            if (depth > 0 && !info.accessor) {
                const Value fn = cur->getSlot(info.slot);
                if (fn.isObject() && fn.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
                    fn.asObject<FunctionHeader>()->code == rtArrayValuesBuiltin) {
                    isArrayValues = true;
                }
            }
        }
        if (!foundLen && cs->lookupProperty(lenKey, info)) {
            foundLen = true;
            if (info.accessor) {
                lenKind = PlainIterCacheEntry::Slow;
            } else if (depth == 0) {
                lenKind = PlainIterCacheEntry::OwnSlot;
                lenSlot = info.slot;
            } else {
                lenKind = PlainIterCacheEntry::ProtoSlot;
                lenDepth = static_cast<uint8_t>(depth);
                lenSlot = info.slot;
            }
        }
        if (foundIter && foundLen) break;
        const Value proto = cs->prototypeValue();
        if (proto.isNull()) break;
        if (!proto.isObject() || proto.asObject<HeapObjectHeader>()->flags != HeapKind::Plain || depth == 8) {
            chainOk = false;
            break;
        }
        cur = proto.asObject<ObjectHeader>();
    }
    if (!chainOk) return nullptr;
    entry.shape = sh;
    entry.epoch = epoch;
    entry.isArrayValues = isArrayValues;
    entry.lenKind = lenKind;
    entry.lenDepth = lenDepth;
    entry.lenSlot = lenSlot;
    return &entry;
}

Value iteratorMethodOf(Value v) {
    if (!v.isObject()) return Value::fromUndefined();
    if (v.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return proxyMethodOf(v, rtIteratorKey());
    }
    if (v.asObject<HeapObjectHeader>()->flags == HeapKind::Array) {
        // An array is no ObjectHeader: its own `[Symbol.iterator]` lives in the
        // named-properties object and its prototype may be any object, which
        // the full [[Get]] walks.
        Rooted<Value> arrRoot{v};
        Rooted<Value> keyRoot{rtIteratorKey()};
        return rtGetWithReceiver(arrRoot, keyRoot, arrRoot);
    }
    if (!HeapKind::shapeNamesPrototype(v.asObject<HeapObjectHeader>()->flags)) {
        return Value::fromUndefined();
    }
    Rooted<Value> objRoot{v};
    Rooted<Value> keyRoot{rtIteratorKey()};
    return objRoot.get().asObject<ObjectHeader>()->getProp(rtHeap(), keyRoot);
}

bool pristineBuiltinIterator(Value v, IteratorProto kind, bronze_fn_code nextCode) {
    if (!rtIsIteratorObject(v, kind)) return false;
    auto* obj = v.asObject<ObjectHeader>();
    PropertyInfo info;
    if (!obj->shape || !obj->shape->lookupProperty(PropertyKey::forString(keyNext()), info)) {
        return false;
    }
    if (info.accessor) return false;
    const Value next = obj->getSlot(info.slot);
    if (!next.isObject() || next.asObject<HeapObjectHeader>()->flags != HeapKind::Function ||
        next.asObject<FunctionHeader>()->code != nextCode) {
        return false;
    }
    const Value hook = iteratorMethodOf(v);
    return hook.isObject() && hook.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
           hook.asObject<FunctionHeader>()->code == iteratorProtoSelf;
}

void openProtocolFromMethod(Rooted<Value>& recRoot, Rooted<Value>& srcRoot,
                            Rooted<Value>& method) {
    Rooted<Value> iter{callMethod(method, srcRoot)};
    if (!iter.get().isObject()) {
        rtThrowTypeError("the result of Symbol.iterator is not an object");
        return;
    }
    Rooted<Value> next{namedProp(iter.get(), keyNext())};
    if (!isCallable(next.get())) {
        rtThrowTypeError("the iterator has no `next` method");
        return;
    }
    auto* rec = recRoot.get().asObject<IterRecordHeader>();
    rec->kind = Value::fromDouble(static_cast<double>(IterRecordHeader::Protocol));
    rec->target = iter.get();
    rec->nextFn = next.get();
}

void throwNotIterable(Value source, bool named) {
    if (named) rtThrowNotIterable(source);
    else rtThrowTypeError(rtIterableKindName(source) + " is not iterable");
}

void openProtocol(Rooted<Value>& recRoot, Rooted<Value>& srcRoot, bool named) {
    Rooted<Value> method{iteratorMethodOf(srcRoot.get())};
    if (!isCallable(method.get())) {
        throwNotIterable(srcRoot.get(), named);
        return;
    }
    openProtocolFromMethod(recRoot, srcRoot, method);
}

// Whether the array's `[Symbol.iterator]` is the intrinsic %Array.prototype.values%,
// which is what lets an ARRAY record step its elements directly. An array with
// the intrinsic prototype and no named properties answers that without a
// lookup: Array.prototype is frozen with every intrinsic (lockdown.h),
// so its `[Symbol.iterator]` is `values` for good. An own or inherited override
// (`a[Symbol.iterator] = ...`, a subclass's method) is the lookup's to find.
// The iterator's `next` needs no check: it is an own property of each iterator
// object (builtin_array_iterator.cpp), never read from %ArrayIteratorPrototype%.
bool arrayIterationIntrinsic(Rooted<Value>& src) {
    const auto* arr = src.get().asObject<ArrayHeader>();
    if (!(arr->reserved & ArrayHeader::kHasCustomPrototype) && arr->isBare()) return true;
    const Value method = iteratorMethodOf(src.get());
    return method.isObject() && method.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
           method.asObject<FunctionHeader>()->code == rtArrayValuesBuiltin;
}

bool stepFast(IterRecordHeader* rec) {
    const uint32_t i = rec->cursorOf();
    switch (rec->kindOf()) {
        case IterRecordHeader::Array: {
            auto* arr = rec->target.asObject<ArrayHeader>();
            if (i >= arr->length) return false;
            // 23.1.5.2.1's Get: a hole is what the chain holds at the index,
            // which only a chain holding one can make other than `undefined`
            // (rt_array_holes.cpp). That read can run a getter, so the record
            // is reached again through its root afterwards (every caller
            // re-reads it from its own root, too).
            if (!arr->hasElem(i) && rtArrayChainHoldsIndex(rec->target)) {
                Rooted<Value> recRoot{Value::fromObject(rec)};
                Rooted<Value> elem{rtArrayIndexGet(rec->target, i)};
                rec = recRoot.get().asObject<IterRecordHeader>();
                rec->current = elem.get();
            } else {
                rec->current = arr->getElem(i);
            }
            rec->cursor = Value::fromDouble(static_cast<double>(i + 1));
            return true;
        }
        case IterRecordHeader::TypedArray: {
            auto* view = rec->target.asObject<TypedArrayHeader>();
            if (i >= view->length) {
                auto* buf = view->buffer.asObject<ArrayBufferHeader>();
                if (buf->isDetached()) {
                    rtThrowTypeError("ArrayBuffer is detached");
                } else if (view->isOutOfBounds()) {
                    rtThrowTypeError("TypedArray is out of bounds of its ArrayBuffer");
                }
                return false;
            }
            if (isBigIntElementKind(view->elementKind())) {
                const uint64_t bits = view->rawBits64(i);
                const bool isSigned = view->elementKind() == ElementKind::BigInt64;
                Rooted<Value> recRoot{Value::fromObject(rec)};
                Rooted<Value> elem{rtBigIntFromRawBits64(bits, isSigned)};
                auto* live = recRoot.get().asObject<IterRecordHeader>();
                live->current = elem.get();
                live->cursor = Value::fromDouble(static_cast<double>(i + 1));
                return true;
            }
            rec->current = Value::fromDouble(view->get(i));
            rec->cursor = Value::fromDouble(static_cast<double>(i + 1));
            return true;
        }
        case IterRecordHeader::SetValues:
        case IterRecordHeader::MapEntries: {
            auto* map = rec->target.asObject<MapHeader>();
            uint32_t slot = i;
            while (slot < map->used() && !map->liveAt(slot)) ++slot;
            if (slot >= map->used()) return false;
            rec->cursor = Value::fromDouble(static_cast<double>(slot + 1));
            rec->current = map->keyAt(slot);
            return true;
        }
        case IterRecordHeader::PlainArrayLike: {
            auto* obj = rec->target.asObject<ObjectHeader>();
            const PlainIterCacheEntry* e = lookupPlainArrayLike(obj);
            Value lenVal = Value::fromUndefined();
            bool haveLen = false;
            if (e != nullptr) {
                if (e->lenKind == PlainIterCacheEntry::Absent) return false;
                if (e->lenKind == PlainIterCacheEntry::OwnSlot) {
                    lenVal = obj->getSlot(e->lenSlot);
                    haveLen = true;
                } else if (e->lenKind == PlainIterCacheEntry::ProtoSlot) {
                    bool crossed = false;
                    if (ObjectHeader* holder = obj->cachedProtoHolder(e->lenDepth, crossed)) {
                        lenVal = holder->getSlot(e->lenSlot);
                        haveLen = true;
                    }
                }
            }
            if (haveLen && lenVal.isNumber()) {
                const double d = lenVal.asNumber();
                const uint32_t len =
                    !(d >= 1.0) ? 0u : (d > 4294967295.0 ? 4294967295u : static_cast<uint32_t>(d));
                if (i >= len) return false;
                Rooted<Value> recRoot{Value::fromObject(rec)};
                Rooted<Value> targetRoot{rec->target};
                Rooted<Value> elem{rtArrayLikeElement(targetRoot, i)};
                rec = recRoot.get().asObject<IterRecordHeader>();
                rec->current = elem.get();
                rec->cursor = Value::fromDouble(static_cast<double>(i + 1));
                return true;
            }
            Rooted<Value> recRoot{Value::fromObject(rec)};
            Rooted<Value> targetRoot{rec->target};
            uint32_t len = 0;
            if (!haveLen) {
                len = rtArrayLikeLength(targetRoot);
            } else {
                Rooted<Value> lvRoot{lenVal};
                const double d = rtToNumber(lvRoot.get());
                len = !(d >= 1.0) ? 0u : (d > 4294967295.0 ? 4294967295u : static_cast<uint32_t>(d));
            }
            if (i >= len) return false;
            Rooted<Value> elem{rtArrayLikeElement(targetRoot, i)};
            rec = recRoot.get().asObject<IterRecordHeader>();
            rec->current = elem.get();
            rec->cursor = Value::fromDouble(static_cast<double>(i + 1));
            return true;
        }
        case IterRecordHeader::Generator: {
            Rooted<Value> recRoot{Value::fromObject(rec)};
            Rooted<Value> gen{rec->target};
            Rooted<Value> val{Value::fromUndefined()};
            Value thrown;
            bool ok = false;
            if (rtTryCatch([&] { ok = rtGeneratorStepDirect(gen, val); }, thrown)) {
                recRoot.get().asObject<IterRecordHeader>()->done = Value::fromBool(true);
                rtThrow(thrown);
            }
            if (!ok) return false;
            recRoot.get().asObject<IterRecordHeader>()->current = val.get();
            return true;
        }
        default:
            return false;
    }
}

}  // namespace

void rtForgetPlainIterCache() noexcept {
    for (PlainIterCacheEntry& e : g_plainIterCache) e = {};
    t_plainIterLenKey = nullptr;
}

std::string rtIterableKindName(Value v) {
    if (v.isNumber()) return "a number";
    if (v.isString()) return "a string";
    if (v.isBool()) return "a boolean";
    if (v.isNull()) return "null";
    if (v.isUndefined()) return "undefined";
    if (!v.isObject()) return "a value";
    switch (v.asObject<HeapObjectHeader>()->flags) {
        case 2: return "a function";
        case ArrayBufferHeader::kFlags: return "an ArrayBuffer";
        case DataViewHeader::kFlags: return "a DataView";
        default: return "an object";
    }
}

Value rtOpenIterator(Value source, bool named) {
    Rooted<Value> srcRoot{source};
    uint32_t kind = IterRecordHeader::Protocol;
    if (source.isString()) {
        if (rtStringIteratorPristine()) kind = IterRecordHeader::String;
    } else if (source.isObject()) {
        switch (source.asObject<HeapObjectHeader>()->flags) {
            case HeapKind::Array: {
                if (arrayIterationIntrinsic(srcRoot)) {
                    kind = IterRecordHeader::Array;
                    break;
                }
                Rooted<Value> method{iteratorMethodOf(srcRoot.get())};
                if (!isCallable(method.get())) {
                    throwNotIterable(srcRoot.get(), named);
                }
                return rtGetIteratorFromMethod(srcRoot, method);
            }
            case TypedArrayHeader::kFlags: {
                if (rtTypedArrayIteratorPristine(source.asObject<TypedArrayHeader>())) {
                    kind = IterRecordHeader::TypedArray;
                    break;
                }
                Rooted<Value> method{iteratorMethodOf(srcRoot.get())};
                if (rtIsIntrinsicTypedArrayIterator(method.get())) {
                    kind = IterRecordHeader::TypedArray;
                    break;
                }
                if (!isCallable(method.get())) {
                    throwNotIterable(srcRoot.get(), named);
                }
                return rtGetIteratorFromMethod(srcRoot, method);
            }
            case BRONZE_ABI_OBJ_FLAGS_PLAIN:
                if (rtIsMapOrSet(source)) {
                    const bool isSet = rtIsSetKind(source);
                    Rooted<Value> method{iteratorMethodOf(srcRoot.get())};
                    if (rtIsIntrinsicCollectionIterator(method.get(), isSet)) {
                        kind = isSet ? IterRecordHeader::SetValues : IterRecordHeader::MapEntries;
                        break;
                    }
                    if (!isCallable(method.get())) {
                        throwNotIterable(srcRoot.get(), named);
                    }
                    return rtGetIteratorFromMethod(srcRoot, method);
                }
                if (pristineBuiltinIterator(source, IteratorProto::Map, rtMapIteratorNextCode()) ||
                    pristineBuiltinIterator(source, IteratorProto::Set, rtMapIteratorNextCode())) {
                    kind = IterRecordHeader::MapIterator;
                } else if (pristineBuiltinIterator(source, IteratorProto::Array,
                                                   rtArrayIteratorNextCode())) {
                    kind = IterRecordHeader::ArrayIterator;
                } else if (const PlainIterCacheEntry* e =
                               lookupPlainArrayLike(source.asObject<ObjectHeader>());
                           e != nullptr && e->isArrayValues) {
                    kind = IterRecordHeader::PlainArrayLike;
                } else if (rtIsUnmodifiedGenerator(source)) {
                    kind = IterRecordHeader::Generator;
                }
                break;
            default: break;
        }
    }

    Rooted<Value> recRoot{Value::fromObject(IterRecordHeader::create(rtHeap(), kind))};
    if (kind == IterRecordHeader::Protocol) {
        openProtocol(recRoot, srcRoot, named);
    } else {
        recRoot.get().asObject<IterRecordHeader>()->target = srcRoot.get();
    }
    return recRoot.get();
}

Value rtGetIteratorFromMethod(Rooted<Value>& source, Rooted<Value>& method) {
    if (source.get().isObject() &&
        source.get().asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN &&
        rtIsMapOrSet(source.get())) {
        const bool isSet = rtIsSetKind(source.get());
        if (rtIsIntrinsicCollectionIterator(method.get(), isSet)) {
            const uint32_t kind =
                isSet ? IterRecordHeader::SetValues : IterRecordHeader::MapEntries;
            Rooted<Value> recRoot{Value::fromObject(IterRecordHeader::create(rtHeap(), kind))};
            recRoot.get().asObject<IterRecordHeader>()->target = source.get();
            return recRoot.get();
        }
    }
    Rooted<Value> recRoot{
        Value::fromObject(IterRecordHeader::create(rtHeap(), IterRecordHeader::Protocol))};
    openProtocolFromMethod(recRoot, source, method);
    return recRoot.get();
}

}  // namespace bronze::runtime

namespace bronze::runtime {

namespace {

// 27.1.6 CreateAsyncFromSyncIterator, without the wrapper object: `for await`
// over a sync iterable holds the sync record, and each step does what the
// wrapper's `next` (27.1.6.2.1) and AsyncFromSyncIteratorContinuation
// (27.1.6.4) would. Nothing a program can reach ever sees the wrapper, so
// building one per loop would be an allocation with no observer.
namespace AsyncFromSyncSlot {
enum : uint32_t { Promise, Record, kCount };
}

Value makeIterResult(Rooted<Value>& value, bool done) {
    Rooted<Value> resObj{Value(bronze_create_object())};
    Rooted<Value> keyValue{rtMakeString("value")};
    resObj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), keyValue, value);
    Rooted<Value> keyDone{rtMakeString("done")};
    Rooted<Value> doneVal{Value::fromBool(done)};
    resObj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), keyDone, doneVal);
    return resObj.get();
}

// IfAbruptRejectPromise: the caught throw becomes the rejection.
void rejectWithThrown(Rooted<Value>& promise, Value thrown) {
    Rooted<Value> reason{thrown};
    rtRejectPromise(promise, reason);
}

// 27.1.6.4 step 8, the fulfilled half: `{ value: v, done: false }`.
uint64_t asyncFromSyncOnValue(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> state{Value(env)};
    Rooted<Value> value{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    Rooted<Value> result{makeIterResult(value, false)};
    Rooted<Value> promise{
        state.get().asObject<ObjectHeader>()->internalSlot(AsyncFromSyncSlot::Promise)};
    rtResolvePromise(promise, result);
    return Value::fromUndefined().rawBits();
}

// 27.1.6.4 step 10-11 (ES2025's closeOnRejection): a value that REJECTS closes
// the sync iterator — its `return` runs, and anything that throws is discarded
// in favour of the rejection, as IteratorClose with a throw completion does —
// and then rejects the step, which the loop throws.
uint64_t asyncFromSyncOnRejected(uint64_t env, uint64_t, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> state{Value(env)};
    Rooted<Value> reason{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    Rooted<Value> record{
        state.get().asObject<ObjectHeader>()->internalSlot(AsyncFromSyncSlot::Record)};
    bronze_iter_close(record.get().rawBits(), /*suppress=*/true);
    Rooted<Value> promise{
        state.get().asObject<ObjectHeader>()->internalSlot(AsyncFromSyncSlot::Promise)};
    rtRejectPromise(promise, reason);
    return Value::fromUndefined().rawBits();
}

// One step, answered as a promise for the iterator result. The sync step
// itself is not wrapped: its throw is the iterator's own, so it rejects the
// step without closing anything (27.1.6.2.1 step 5, IfAbruptRejectPromise).
Value asyncFromSyncNext(Rooted<Value>& recRoot) {
    Rooted<Value> promise{rtNewPromise()};
    bool more = false;
    Value thrown;
    if (rtTryCatch([&] { more = bronze_iter_step(recRoot.get().rawBits()); }, thrown)) {
        rejectWithThrown(promise, thrown);
        return promise.get();
    }
    if (!more) {
        Rooted<Value> undef{Value::fromUndefined()};
        Rooted<Value> result{makeIterResult(undef, true)};
        rtResolvePromise(promise, result);
        return promise.get();
    }
    Rooted<Value> value{Value(bronze_iter_value(recRoot.get().rawBits()))};
    // PromiseResolve(%Promise%, value): a thenable's `then` getter may throw,
    // and that too closes the iterator (27.1.6.4 step 6).
    Rooted<Value> wrapper{Value::fromUndefined()};
    if (rtTryCatch([&] { wrapper.set(rtPromiseResolveValue(value)); }, thrown)) {
        Rooted<Value> reason{thrown};
        bronze_iter_close(recRoot.get().rawBits(), /*suppress=*/true);
        rejectWithThrown(promise, reason.get());
        return promise.get();
    }
    Rooted<Value> state{Value::fromObject(ObjectHeader::createWithInternalSlots(
        rtHeap(), rtArena(), rtPlainObjectShape(), AsyncFromSyncSlot::kCount))};
    state.get().asObject<ObjectHeader>()->header.flags = HeapKind::Plain;
    state.get().asObject<ObjectHeader>()->setInternalSlot(AsyncFromSyncSlot::Promise,
                                                          promise.get());
    state.get().asObject<ObjectHeader>()->setInternalSlot(AsyncFromSyncSlot::Record,
                                                          recRoot.get());
    Rooted<Value> onFulfilled{rtMakeNativeClosure(asyncFromSyncOnValue, state, 1)};
    Rooted<Value> onRejected{rtMakeNativeClosure(asyncFromSyncOnRejected, state, 1)};
    Rooted<Value> noCapability{Value::fromUndefined()};
    rtPerformPromiseThen(wrapper, onFulfilled, onRejected, noCapability);
    return promise.get();
}

uint64_t asyncCloseSuppressOnSettle(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return Value::fromUndefined().rawBits();
}

}  // namespace

extern "C" {

uint64_t bronze_iter_open(uint64_t srcBits) {
    recordHelperCall("bronze_iter_open");
    if (const Value forIn = rtOpenForInRecord(Value(srcBits)); !forIn.isUndefined()) {
        return forIn.rawBits();
    }
    return rtOpenIterator(Value(srcBits), /*named=*/true).rawBits();
}

bool bronze_iter_step(uint64_t recBits) {
    recordHelperCall("bronze_iter_step");
    Value recVal(recBits);
    if (!recVal.isObject() ||
        recVal.asObject<HeapObjectHeader>()->flags != IterRecordHeader::kFlags) {
        fatal("internal: iter.step on a value that is not an iteration record");
    }
    Rooted<Value> recRoot{recVal};
    auto* rec = recRoot.get().asObject<IterRecordHeader>();
    if (rec->done.asBool()) return false;

    const uint32_t kind = rec->kindOf();

    if (kind == IterRecordHeader::String) {
        StringHeader* str = rec->target.asString<StringHeader>();
        const uint32_t i = rec->cursorOf();
        const uint32_t len = str->getLength();
        if (i >= len) {
            rec->done = Value::fromBool(true);
            rec->current = Value::fromUndefined();
            return false;
        }
        const uint16_t unit = str->charCodeAt(i);
        const bool pair = i + 1 < len && isSurrogatePair(unit, str->charCodeAt(i + 1));
        Value piece;
        if (pair) {
            const uint16_t units[2] = {unit, str->charCodeAt(i + 1)};
            piece = Value::fromString(StringHeader::createUTF16(rtHeap(), units, 2));
        } else if (unit < 0x100) {
            piece = Value::fromString(
                StringHeader::latin1CharInArena(rtArena(), static_cast<uint8_t>(unit)));
        } else {
            piece = Value::fromString(StringHeader::createUTF16(rtHeap(), &unit, 1));
        }
        rec = recRoot.get().asObject<IterRecordHeader>();
        rec->current = piece;
        rec->cursor = Value::fromDouble(static_cast<double>(i + (pair ? 2 : 1)));
        return true;
    }

    if (kind == IterRecordHeader::MapEntries) {
        const bool stepped = stepFast(rec);
        rec = recRoot.get().asObject<IterRecordHeader>();
        if (!stepped) {
            rec->done = Value::fromBool(true);
            rec->current = Value::fromUndefined();
            return false;
        }
        const uint32_t slot = rec->cursorOf() - 1;
        Rooted<Value> k{rec->target.asObject<MapHeader>()->keyAt(slot)};
        Rooted<Value> v{rec->target.asObject<MapHeader>()->valueAt(slot)};
        Rooted<Value> pair{Value(bronze_create_array(2))};
        auto* arr = pair.get().asObject<ArrayHeader>();
        arr->elementsData()[0] = k.get();
        arr->elementsData()[1] = v.get();
        // Born with the bit a claim would give it (builtin_map_iterator.cpp).
        arr->settleNumbers(k.get().isNumber() && v.get().isNumber());
        recRoot.get().asObject<IterRecordHeader>()->current = pair.get();
        return true;
    }

    if (kind == IterRecordHeader::MapIterator || kind == IterRecordHeader::ArrayIterator) {
        Rooted<Value> it{rec->target};
        Value produced = Value::fromUndefined();
        const bool stepped = kind == IterRecordHeader::MapIterator
                                 ? rtMapIteratorStep(it, produced)
                                 : rtArrayIteratorStep(it, produced);
        rec = recRoot.get().asObject<IterRecordHeader>();
        if (!stepped) {
            rec->done = Value::fromBool(true);
            rec->current = Value::fromUndefined();
            return false;
        }
        rec->current = produced;
        return true;
    }

    if (kind != IterRecordHeader::Protocol) {
        const bool stepped = stepFast(rec);
        rec = recRoot.get().asObject<IterRecordHeader>();
        if (stepped) return true;
        rec->done = Value::fromBool(true);
        rec->current = Value::fromUndefined();
        // A for-in's record is dead once its step answers done (the loop
        // branches to its exit), so it goes back to the pool it came from.
        if (kind == IterRecordHeader::Array) rtReleaseForInRecord(recRoot.get());
        return false;
    }

    Rooted<Value> nextFn{rec->nextFn};
    Rooted<Value> iterObj{rec->target};
    Rooted<Value> result{Value::fromUndefined()};
    Rooted<Value> produced{Value::fromUndefined()};
    bool finished = false;
    // A throw out of `next`, or out of reading the result, leaves the record
    // done: the loop must not then close an iterator that just failed
    // (7.4.9 is not reached from IteratorStep's own abrupt completion).
    Value thrown;
    const bool threw = rtTryCatch(
        [&] {
            result.set(callMethod(nextFn, iterObj));
            if (!result.get().isObject()) {
                rtThrowTypeError("the iterator result is not an object");
            }
            finished = bronze_truthy(namedProp(result.get(), keyDone()).rawBits());
            if (!finished) produced.set(namedProp(result.get(), keyValue()));
        },
        thrown);
    rec = recRoot.get().asObject<IterRecordHeader>();
    if (threw) {
        rec->done = Value::fromBool(true);
        rtThrow(thrown);
    }
    if (finished) {
        rec->done = Value::fromBool(true);
        rec->current = Value::fromUndefined();
        return false;
    }
    rec->current = produced.get();
    return true;
}

uint64_t bronze_iter_value(uint64_t recBits) {
    recordHelperCall("bronze_iter_value");
    Value recVal(recBits);
    if (!recVal.isObject() ||
        recVal.asObject<HeapObjectHeader>()->flags != IterRecordHeader::kFlags) {
        fatal("internal: iter.value on a value that is not an iteration record");
    }
    return recVal.asObject<IterRecordHeader>()->current.rawBits();
}

void bronze_iter_close(uint64_t recBits, bool suppress) {
    recordHelperCall("bronze_iter_close");
    Value recVal(recBits);
    if (!recVal.isObject() ||
        recVal.asObject<HeapObjectHeader>()->flags != IterRecordHeader::kFlags) {
        fatal("internal: iter.close on a value that is not an iteration record");
    }
    Rooted<Value> recRoot{recVal};
    auto* rec = recRoot.get().asObject<IterRecordHeader>();
    if (rec->kindOf() < IterRecordHeader::Protocol || rec->kindOf() == IterRecordHeader::PlainArrayLike ||
        rec->done.asBool()) {
        return;
    }
    rec->done = Value::fromBool(true);

    Rooted<Value> iterObj{rec->target};
    if (rec->kindOf() == IterRecordHeader::Generator && rtGeneratorReturnIsDefault(iterObj.get())) {
        if (suppress) {
            Value ignored;
            rtTryCatch([&] { rtGeneratorReturnDirect(iterObj); }, ignored);
        } else {
            rtGeneratorReturnDirect(iterObj);
        }
        return;
    }
    // 7.4.9 with a throw completion: the caller holds the original throw and
    // re-raises it, so whatever `return` does — its lookup, its call, its
    // result — is discarded.
    if (suppress) {
        Value ignored;
        rtTryCatch(
            [&] {
                Rooted<Value> ret{namedProp(iterObj.get(), keyReturn())};
                if (isCallable(ret.get())) callMethod(ret, iterObj);
            },
            ignored);
        return;
    }
    Rooted<Value> ret{namedProp(iterObj.get(), keyReturn())};
    if (!isCallable(ret.get())) return;
    Rooted<Value> result{callMethod(ret, iterObj)};
    if (!result.get().isObject()) {
        rtThrowTypeError("iterator return() result is not an object");
    }
}

uint64_t bronze_iter_rest(uint64_t recBits) {
    recordHelperCall("bronze_iter_rest");
    Rooted<Value> recRoot{Value(recBits)};
    Rooted<Value> out{Value(bronze_create_array(0))};
    while (bronze_iter_step(recRoot.get().rawBits())) {
        Rooted<Value> elem{Value(bronze_iter_value(recRoot.get().rawBits()))};
        const uint32_t at = out.get().asObject<ArrayHeader>()->length;
        out.get().asObject<ArrayHeader>()->setElem(rtHeap(), at, elem);
    }
    // Born with its NUMBERS / NO_CLAIM bit (bronze_rest_args).
    out.get().asObject<ArrayHeader>()->settleNumbers();
    return out.get().rawBits();
}

uint64_t bronze_async_iter_open(uint64_t srcBits) {
    recordHelperCall("bronze_async_iter_open");
    return rtOpenAsyncIterator(Value(srcBits), /*named=*/true).rawBits();
}

uint64_t bronze_async_iter_next(uint64_t recBits) {
    recordHelperCall("bronze_async_iter_next");
    Value recVal(recBits);
    if (!recVal.isObject() ||
        recVal.asObject<HeapObjectHeader>()->flags != IterRecordHeader::kFlags) {
        fatal("internal: async_iter.next on a value that is not an iteration record");
    }
    Rooted<Value> recRoot{recVal};
    auto* rec = recRoot.get().asObject<IterRecordHeader>();
    if (rec->kindOf() == IterRecordHeader::AsyncProtocol) {
        Rooted<Value> nextFn{rec->nextFn};
        Rooted<Value> target{rec->target};
        return callMethod(nextFn, target).rawBits();
    }
    return asyncFromSyncNext(recRoot).rawBits();
}

uint64_t bronze_async_iter_close(uint64_t recBits, bool suppress) {
    recordHelperCall("bronze_async_iter_close");
    Value recVal(recBits);
    if (!recVal.isObject() ||
        recVal.asObject<HeapObjectHeader>()->flags != IterRecordHeader::kFlags) {
        fatal("internal: async_iter.close on a value that is not an iteration record");
    }
    Rooted<Value> recRoot{recVal};
    auto* rec = recRoot.get().asObject<IterRecordHeader>();
    if (rec->kindOf() < IterRecordHeader::Protocol || rec->done.asBool()) {
        return Value::fromUndefined().rawBits();
    }
    rec->done = Value::fromBool(true);

    Rooted<Value> iterObj{rec->target};
    if (suppress) {
        Rooted<Value> result{Value::fromUndefined()};
        bool called = false;
        Value ignored;
        if (rtTryCatch(
                [&] {
                    Rooted<Value> ret{namedProp(iterObj.get(), keyReturn())};
                    if (isCallable(ret.get())) {
                        called = true;
                        result.set(callMethod(ret, iterObj));
                    }
                },
                ignored) ||
            !called) {
            return Value::fromUndefined().rawBits();
        }
        Rooted<Value> wrapper{Value::fromUndefined()};
        if (rtTryCatch([&] { wrapper.set(rtPromiseResolveValue(result)); }, ignored)) {
            return Value::fromUndefined().rawBits();
        }
        Rooted<Value> settled{rtNewPromise()};
        Rooted<Value> undefEnv{Value::fromUndefined()};
        Rooted<Value> onSettle{rtMakeNativeClosure(asyncCloseSuppressOnSettle, undefEnv, 1)};
        rtPerformPromiseThen(wrapper, onSettle, onSettle, settled);
        return settled.get().rawBits();
    }
    Rooted<Value> ret{namedProp(iterObj.get(), keyReturn())};
    if (ret.get().isUndefined() || ret.get().isNull()) {
        return Value::fromUndefined().rawBits();
    }
    if (!isCallable(ret.get())) {
        rtThrowTypeError("iterator return property is not callable");
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> result{callMethod(ret, iterObj)};
    if (result.get().isUndefined() || result.get().isNull()) {
        return rtPromiseResolveValue(result).rawBits();
    }
    return result.get().rawBits();
}

}  // extern "C"

Value asyncIteratorMethodOf(Value v) {
    if (!v.isObject()) return Value::fromUndefined();
    if (v.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return proxyMethodOf(v, rtAsyncIteratorKey());
    }
    if (!HeapKind::shapeNamesPrototype(v.asObject<HeapObjectHeader>()->flags)) {
        return Value::fromUndefined();
    }
    Rooted<Value> objRoot{v};
    Rooted<Value> keyRoot{rtAsyncIteratorKey()};
    return objRoot.get().asObject<ObjectHeader>()->getProp(rtHeap(), keyRoot);
}

Value rtOpenAsyncIterator(Value source, bool named) {
    Rooted<Value> srcRoot{source};
    Rooted<Value> asyncMethod{asyncIteratorMethodOf(srcRoot.get())};
    if (isCallable(asyncMethod.get())) {
        Rooted<Value> iter{callMethod(asyncMethod, srcRoot)};
        if (!iter.get().isObject()) {
            rtThrowTypeError("the result of Symbol.asyncIterator is not an object");
            return Value::fromUndefined();
        }
        Rooted<Value> next{namedProp(iter.get(), keyNext())};
        if (!isCallable(next.get())) {
            rtThrowTypeError("the async iterator has no `next` method");
            return Value::fromUndefined();
        }
        Rooted<Value> recRoot{Value::fromObject(
            IterRecordHeader::create(rtHeap(), IterRecordHeader::AsyncProtocol))};
        auto* rec = recRoot.get().asObject<IterRecordHeader>();
        rec->target = iter.get();
        rec->nextFn = next.get();
        return recRoot.get();
    }
    // No @@asyncIterator: the SYNC record, which bronze_async_iter_next steps
    // as CreateAsyncFromSyncIterator's `next` would (asyncFromSyncNext).
    return rtOpenIterator(srcRoot.get(), named);
}

}  // namespace bronze::runtime
