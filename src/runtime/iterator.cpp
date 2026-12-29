// The iterator protocol: %IteratorPrototype%, %AsyncIteratorPrototype%,
// the per-kind prototypes and shape initialization, and result object creation.

#include "runtime/iterator.h"
#include "runtime/iterator_internal.h"

#include <cstring>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/async_generator.h"
#include "runtime/exception.h"
#include "runtime/fn.h"
#include "runtime/generator.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/promise.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/symbol.h"

namespace bronze::runtime {

bool isCallable(Value v) {
    return rtIsCallableValue(v);
}

Value callMethod(Rooted<Value>& fn, Rooted<Value>& thisValue) {
    return Value(bronze_dynamic_call(fn.get().rawBits(), thisValue.get().rawBits(), 0, nullptr));
}

Value namedProp(Value obj, StringHeader* key) {
    if (!obj.isObject()) return Value::fromUndefined();
    const uint16_t kind = obj.asObject<HeapObjectHeader>()->flags;
    if (kind == ProxyHeader::kFlags) {
        Rooted<Value> objRoot{obj};
        Rooted<Value> keyRoot{rtKeyAsValue(key)};
        return rtProxyGet(objRoot.get(), keyRoot.get(), objRoot.get());
    }
    if (!HeapKind::shapeNamesPrototype(kind)) return Value::fromUndefined();
    Rooted<Value> objRoot{obj};
    Rooted<Value> keyRoot{Value::fromString(key)};
    return objRoot.get().asObject<ObjectHeader>()->getProp(rtHeap(), keyRoot);
}

Value proxyMethodOf(Value proxy, Value symbolKey) {
    Rooted<Value> objRoot{proxy};
    Rooted<Value> keyRoot{symbolKey};
    Rooted<Value> method{rtProxyGet(objRoot.get(), keyRoot.get(), objRoot.get())};
    if (method.get().isNull() || method.get().isUndefined()) return Value::fromUndefined();
    return method.get();
}

static StringHeader* internKey(const char* text) {
    return StringHeader::createLatin1InArena(rtArena(), text, static_cast<uint32_t>(std::strlen(text)));
}

StringHeader* keyNext() {
    static thread_local StringHeader* k = internKey("next");
    return k;
}
StringHeader* keyDone() {
    static thread_local StringHeader* k = internKey("done");
    return k;
}
StringHeader* keyValue() {
    static thread_local StringHeader* k = internKey("value");
    return k;
}
StringHeader* keyReturn() {
    static thread_local StringHeader* k = internKey("return");
    return k;
}

Value rtIteratorKey() { return Value::fromSymbol(rtSymbolIterator()); }
Value rtAsyncIteratorKey() { return Value::fromSymbol(rtSymbolAsyncIterator()); }

uint64_t iteratorProtoSelf(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    return thisBits;
}

namespace {

uint64_t asyncIteratorProtoSelf(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    recordHelperCall("asyncIteratorProtoSelf");
    return thisBits;
}

uint64_t iteratorProtoDispose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> retKey{rtMakeString("return")};
    Rooted<Value> retMethod{Value(bronze_elem_get(self.get().rawBits(), retKey.get().rawBits()))};
    if (!retMethod.get().isUndefined() && !retMethod.get().isNull()) {
        if (!rtIsCallableValue(retMethod.get())) {
            return rtThrowTypeError("Iterator.prototype[Symbol.dispose]: return is not a function")
                .rawBits();
        }
        bronze_dynamic_call(retMethod.get().rawBits(), self.get().rawBits(), 0, nullptr);
    }
    return Value::fromUndefined().rawBits();
}

uint64_t asyncDisposeReturnUndefined(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return Value::fromUndefined().rawBits();
}

uint64_t asyncIteratorProtoAsyncDispose(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> cap{rtNewPromiseCapabilityForIntrinsic()};
    const bool ok = rtRejectCapabilityOnThrow(cap, [&] {
        Rooted<Value> retKey{rtMakeString("return")};
        Rooted<Value> retMethod{Value(bronze_elem_get(self.get().rawBits(), retKey.get().rawBits()))};
        if (retMethod.get().isUndefined() || retMethod.get().isNull()) {
            Rooted<Value> undef{Value::fromUndefined()};
            rtSettleCapability(cap, undef, /*reject=*/false);
            return;
        }
        if (!rtIsCallableValue(retMethod.get())) {
            rtThrowTypeError("AsyncIterator.prototype[Symbol.asyncDispose]: return is not a function");
        }
        Rooted<Value> res{
            Value(bronze_dynamic_call(retMethod.get().rawBits(), self.get().rawBits(), 0, nullptr))};
        Rooted<Value> p{rtPromiseResolveValue(res)};
        Rooted<Value> onFulfilled{rtNativeFunction(asyncDisposeReturnUndefined, 0, "", 0)};
        Rooted<Value> onRejected{Value::fromUndefined()};
        rtPerformPromiseThen(p, onFulfilled, onRejected, cap);
    });
    (void)ok;
    return rtCapabilityPromise(cap.get()).rawBits();
}

struct ProtoEntry {
    Value proto = Value::fromUndefined();
    Shape* shape = nullptr;
};

ProtoEntry& protoEntry(IteratorProto kind) {
    static thread_local ProtoEntry table[9];
    return table[static_cast<uint32_t>(kind)];
}

Value iteratorPrototypeRoot() {
    static thread_local Value root = Value::fromUndefined();
    if (root.isObject()) return root;
    Rooted<Value> obj{
        Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    Rooted<Value> key{rtIteratorKey()};
    Rooted<Value> self{rtNativeFunction(iteratorProtoSelf, 0, "[Symbol.iterator]", 0)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, self);
    {
        Rooted<Value> dispKey{Value::fromSymbol(rtSymbolDispose())};
        Rooted<Value> dispFn{rtNativeFunction(iteratorProtoDispose, 0, "[Symbol.dispose]", 0)};
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), dispKey, dispFn, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true);
    }
    rtInstallIteratorHelpers(obj);
    rtInstallIteratorPrototypeAccessors(obj);
    root = obj.get();
    rtHeap().add_permanent_root(&root);
    return root;
}

Value asyncIteratorPrototypeRoot() {
    static thread_local Value root = Value::fromUndefined();
    if (root.isObject()) return root;
    Rooted<Value> obj{
        Value::fromObject(ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape()))};
    Rooted<Value> key{rtAsyncIteratorKey()};
    Rooted<Value> self{rtNativeFunction(asyncIteratorProtoSelf, 0, "[Symbol.asyncIterator]", 0)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, self);
    {
        Rooted<Value> dispKey{Value::fromSymbol(rtSymbolAsyncDispose())};
        Rooted<Value> dispFn{
            rtNativeFunction(asyncIteratorProtoAsyncDispose, 0, "[Symbol.asyncDispose]", 0)};
        obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), dispKey, dispFn, nullptr,
                                                    /*enumerable=*/false, /*defineOwn=*/true);
    }
    root = obj.get();
    rtHeap().add_permanent_root(&root);
    return root;
}

constexpr uint32_t kInternalSlots[] = {
    MapIteratorSlot::kCount,
    MapIteratorSlot::kCount,
    ArrayIteratorSlot::kCount,
    RegExpStringIteratorSlot::kCount,
    GeneratorSlot::kCount,
    StringIteratorSlot::kCount,
    AsyncGeneratorSlot::kCount,
    IteratorHelperSlot::kCount,
    IteratorHelperSlot::kCount,
};

// The one method of an iterator prototype that has no more than one.
void installNext(Rooted<Value>& proto, bronze_fn_code code) {
    const NativeMethod method[] = {{"next", code, 0, 0}};
    rtDefineMethods(proto, method, 1);
}

Shape* iteratorObjectShape(IteratorProto kind) {
    ProtoEntry& entry = protoEntry(kind);
    if (entry.shape) return entry.shape;
    Rooted<Value> parent{kind == IteratorProto::AsyncGenerator ? asyncIteratorPrototypeRoot()
                                                              : iteratorPrototypeRoot()};
    Rooted<Value> proto{Value::fromObject(
        ObjectHeader::create(rtHeap(), rtArena(), rtRootShapeForPrototype(parent.get())))};
    entry.proto = proto.get();
    rtHeap().add_permanent_root(&entry.proto);
    if (kind == IteratorProto::Generator) {
        rtInstallGeneratorPrototype(proto);
        entry.proto = proto.get();
    } else if (kind == IteratorProto::AsyncGenerator) {
        rtInstallAsyncGeneratorPrototype(proto);
        entry.proto = proto.get();
    } else if (kind == IteratorProto::Helper) {
        rtInstallIteratorHelperPrototype(proto);
        entry.proto = proto.get();
    } else if (kind == IteratorProto::Wrap) {
        rtInstallIteratorWrapPrototype(proto);
        entry.proto = proto.get();
    }
    switch (kind) {
        case IteratorProto::Map:
            installNext(proto, rtMapIteratorNextCode());
            rtDefineToStringTag(proto, "Map Iterator");
            break;
        case IteratorProto::Set:
            installNext(proto, rtSetIteratorNextCode());
            rtDefineToStringTag(proto, "Set Iterator");
            break;
        case IteratorProto::Array:
            installNext(proto, rtArrayIteratorNextCode());
            rtDefineToStringTag(proto, "Array Iterator");
            break;
        case IteratorProto::RegExpString:
            installNext(proto, rtRegExpStringIteratorNextCode());
            rtDefineToStringTag(proto, "RegExp String Iterator");
            break;
        case IteratorProto::Generator:
            rtDefineToStringTag(proto, "Generator");
            break;
        case IteratorProto::String:
            installNext(proto, rtStringIteratorNextCode());
            rtDefineToStringTag(proto, "String Iterator");
            break;
        case IteratorProto::AsyncGenerator:
            rtDefineToStringTag(proto, "AsyncGenerator");
            break;
        case IteratorProto::Helper:
            rtDefineToStringTag(proto, "Iterator Helper");
            break;
        case IteratorProto::Wrap:
            break;
    }
    entry.proto = proto.get();
    entry.shape = rtNewRootShape(entry.proto);
    return entry.shape;
}

}  // namespace

Value rtCreateIterResult(Rooted<Value>& value, bool done) {
    static thread_local Shape* shape = nullptr;
    if (shape == nullptr) {
        uint32_t slot = 0;
        Shape* s = rtPlainObjectShape()->addPropertyKey(
            rtArena(), PropertyKey::forString(keyValue()), slot, /*is_enumerable=*/true,
            /*is_accessor=*/false, /*is_writable=*/true, /*is_configurable=*/true,
            SlotRepr::Boxed);
        s = s->addPropertyKey(rtArena(), PropertyKey::forString(keyDone()), slot,
                              /*is_enumerable=*/true, /*is_accessor=*/false,
                              /*is_writable=*/true, /*is_configurable=*/true, SlotRepr::Boxed);
        shape = s;
    }
    ObjectHeader* obj = ObjectHeader::create(rtHeap(), rtArena(), shape);
    obj->header.flags = HeapKind::Plain;
    static_assert(ObjectHeader::kInlineSlots >= 2, "a result's two slots are inline");
    obj->setSlot(0, value.get());
    obj->setSlot(1, Value::fromBool(done));
    return Value::fromObject(obj);
}

Value rtNewIteratorObject(IteratorProto kind) {
    const uint32_t slots = kInternalSlots[static_cast<uint32_t>(kind)];
    ObjectHeader* obj = ObjectHeader::createWithInternalSlots(rtHeap(), rtArena(),
                                                              iteratorObjectShape(kind), slots);
    obj->header.flags = BRONZE_ABI_OBJ_FLAGS_PLAIN;
    return Value::fromObject(obj);
}

Shape* rtIteratorObjectShape(IteratorProto kind) { return iteratorObjectShape(kind); }

bool rtIsIteratorObject(Value v, IteratorProto kind) {
    if (!v.isObject()) return false;
    HeapObjectHeader* hdr = v.asObject<HeapObjectHeader>();
    if (hdr->flags != BRONZE_ABI_OBJ_FLAGS_PLAIN) return false;
    auto* obj = reinterpret_cast<ObjectHeader*>(hdr);
    if (obj->internalSlotCount() != kInternalSlots[static_cast<uint32_t>(kind)]) return false;
    // A generator inherits from its function's `prototype`, whatever that is.
    if (kind == IteratorProto::Generator || kind == IteratorProto::AsyncGenerator) {
        static_assert(uint32_t{GeneratorSlot::Brand} == uint32_t{AsyncGeneratorSlot::Brand} &&
                      uint32_t{GeneratorSlot::Function} == uint32_t{AsyncGeneratorSlot::Function});
        return obj->internalSlot(GeneratorSlot::Brand).rawBits() == Value::fromBool(true).rawBits();
    }
    const Shape* root = obj->shape ? obj->shape->root : nullptr;
    return root && root->prototype.rawBits() == rtIteratorPrototype(kind).rawBits();
}

Value rtIteratorPrototype(IteratorProto kind) {
    iteratorObjectShape(kind);
    return protoEntry(kind).proto;
}

Value rtIteratorSharedPrototype() { return iteratorPrototypeRoot(); }

bool rtIsIteratorProtoSelfCode(bronze_fn_code code) noexcept { return code == &iteratorProtoSelf; }

}  // namespace bronze::runtime
