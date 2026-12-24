// Subclassing a native constructor: which native object a `new` allocates,
// where the subclass's prototype lives on one, and how a read finds it.
// runtime/native_base.h carries the design; this file is its implementation and
// the single list of which natives are subclassable.

#include "runtime/native_base.h"

#include <cstring>
#include <string>

#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/promise.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/stack_locals.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/weak_ref.h"

namespace bronze::runtime {

namespace {

bool isFunctionObject(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Function;
}

// Give an array subclass instance's ordinary half the [[Prototype]] 10.1.14
// derived: its shape moves from the bare array root to the bare root over that
// prototype, before it has any named property.
//
// The root is swapped here rather than through `setPrototype`, and it is not a
// shortcut: `setPrototype` puts an object into DICTIONARY mode by design (a
// prototype lives on a shape's root, so swapping one needs a shape of this
// object's own), and a dictionary per subclass instance would cost every one
// of them its shape sharing and its inline caches. The memoized bare root
// gives every instance of a class ONE root shape, which is what an ordinary
// class instance gets.
//
// Skipped entirely when `proto` is not a subclass's: `new Array()` reaches here
// with %Array.prototype%, and it must stay at the bare array shape — an array
// off it has left the method-cache fast path (rt_prop.cpp fills the
// array-method IC only for a bare array, which is precisely the guard that
// keeps a subclass instance off it).
void attachSubclassPrototype(Rooted<Value>& self, Rooted<Value>& proto) {
    if (!proto.get().isObject()) return;
    if (rtIsArrayPrototypeObject(proto.get())) return;
    if (auto* protoHdr = proto.get().asObject<HeapObjectHeader>();
        HeapKind::shapeNamesPrototype(protoHdr->flags)) {
        Shape::markObjectAsPrototype(rtArena(), reinterpret_cast<ObjectHeader*>(protoHdr));
    }
    Shape* root = rtBareRootShapeForPrototype(proto.get());
    self.get().asObject<ArrayHeader>()->shape = root;
    self.get().asObject<ArrayHeader>()->reserved |= ArrayHeader::kHasCustomPrototype;
}

}  // namespace

uint8_t rtNativeBaseOf(Value fn) {
    if (!isFunctionObject(fn)) return NativeBase::None;
    if (const uint8_t recorded = fn.asObject<FunctionHeader>()->native_base;
        recorded != NativeBase::None) {
        return recorded;
    }
    // Every probe below can materialise the intrinsic it compares against, so
    // the argument is re-read from a root between them rather than compared as
    // the address it had on entry.
    Rooted<Value> f{fn};
    if (rtIsArrayConstructor(f.get())) return NativeBase::Array;
    if (rtIsPromiseConstructor(f.get())) return NativeBase::Promise;
    if (const char* name = rtMapConstructorName(f.get())) {
        return std::strcmp(name, "Map") == 0 ? NativeBase::Map : NativeBase::Set;
    }
    if (const char* name = rtWeakCollectionConstructorName(f.get())) {
        return std::strcmp(name, "WeakMap") == 0 ? NativeBase::WeakMap : NativeBase::WeakSet;
    }
    if (const char* name = rtWeakRefConstructorName(f.get())) {
        return std::strcmp(name, "WeakRef") == 0 ? NativeBase::WeakRef
                                                 : NativeBase::FinalizationRegistry;
    }
    return NativeBase::None;
}

void rtInheritNativeBase(Rooted<Value>& derived, Rooted<Value>& base) {
    if (!isFunctionObject(derived.get())) return;
    // The answer FIRST, then the store: reading it can allocate, and a
    // `derived.get()` evaluated before that allocation would be written through
    // a pointer the collector has already retired.
    const uint8_t inherited = rtNativeBaseOf(base.get());
    derived.get().asObject<FunctionHeader>()->native_base = inherited;
}

void rtRealizeNativeStatics(Rooted<Value>& ctor) {
    // One family answers statics beside the value, and realizes them off the
    // very table its read path uses. It is not asked which constructor this
    // is: it answers false for a function that is not its own.
    rtInstallGlobalConstructorStatics(ctor);
}

namespace {

// An instance with `proto` for its [[Prototype]], from that prototype's root
// shape (an array's is `proto` itself, attached after).
Value allocateNativeBase(uint8_t kind, Rooted<Value>& proto, Shape* shape);

// The builtin constructor a subclass comes from: itself for a builtin.
Value nativeConstructorUnder(Value fn) {
    Rooted<Value> at{fn};
    while (isFunctionObject(at.get()) && !at.get().asObject<FunctionHeader>()->isNativeCode()) {
        const uint64_t bits = at.get().rawBits();
        at.set(Value(objectGetPrototypeOf(0, 0, 1, &bits)));
    }
    if (!isFunctionObject(at.get())) fatal("internal: a subclass of a native with no native above it");
    return at.get();
}

}  // namespace

Value rtAllocateNativeBaseInstance(uint8_t kind, Rooted<Value>& target, Rooted<Value>& newTarget) {
    Value boundTarget, boundThis, boundArgs;
    if (isFunctionObject(newTarget.get()) &&
        !rtBoundFunctionState(newTarget.get(), boundTarget, boundThis, boundArgs)) {
        rtEnsureFunctionPrototype(newTarget);
        if (newTarget.get().asObject<FunctionHeader>()->prototype.isObject()) {
            return rtAllocateNativeBaseInstance(kind, newTarget);
        }
    } else {
        // 10.1.14 for a proxy, whose `get` trap this runs, and for a bound
        // function, which has no `prototype` unless it was given one.
        Rooted<Value> key{rtMakeString("prototype")};
        Rooted<Value> proto{Value(bronze_elem_get(newTarget.get().rawBits(), key.get().rawBits()))};
        if (proto.get().isObject()) {
            return allocateNativeBase(kind, proto, rtDefaultRootShapeForPrototype(proto.get()));
        }
    }
    // Step 4: the intrinsic's own prototype.
    Rooted<Value> native{nativeConstructorUnder(target.get())};
    return rtAllocateNativeBaseInstance(kind, native);
}

Value rtAllocateNativeBaseInstance(uint8_t kind, Rooted<Value>& ctor) {
    // 10.1.14 GetPrototypeFromConstructor is `Get(constructor, "prototype")`,
    // and for a class that is the object `extends` built; for the intrinsic
    // itself it is the intrinsic's own prototype. Either way the constructor
    // holds the memoized root shape for it in `instance_shape`, which every
    // kind below but an array allocates from — an ordinary object with
    // internal slots, whose [[Prototype]] is its shape's.
    rtEnsureFunctionPrototype(ctor);
    Shape* shape = ctor.get().asObject<FunctionHeader>()->instance_shape;
    // An exotic object's internal slots sit after the DEFAULT inline slots,
    // so its shape must have that many. A NewTarget that is an ordinary class
    // (`Reflect.construct(Map, [], C)`) has a root sized for C's own
    // instances; the exotic one takes the memoized root over the same
    // prototype instead.
    if (shape != nullptr && shape->inline_slots != Shape::kDefaultInlineSlots) {
        shape = rtDefaultRootShapeForPrototype(shape->prototypeValue());
    }
    Rooted<Value> proto{ctor.get().asObject<FunctionHeader>()->prototype};
    return allocateNativeBase(kind, proto, shape);
}

namespace {

Value allocateNativeBase(uint8_t kind, Rooted<Value>& proto, Shape* shape) {
    switch (kind) {
        case NativeBase::Array: {
            Rooted<Value> self{Value::fromObject(ArrayHeader::create(rtHeap()))};
            attachSubclassPrototype(self, proto);
            return self.get();
        }
        case NativeBase::Map:
            return rtNewMapWithShape(shape, /*isSet=*/false);
        case NativeBase::Set:
            return rtNewMapWithShape(shape, /*isSet=*/true);
        case NativeBase::WeakMap:
            return rtNewWeakCollectionWithShape(shape, /*isWeakSet=*/false);
        case NativeBase::WeakSet:
            return rtNewWeakCollectionWithShape(shape, /*isWeakSet=*/true);
        case NativeBase::WeakRef:
            return rtNewWeakRefWithShape(shape, /*isRegistry=*/false);
        case NativeBase::FinalizationRegistry:
            return rtNewWeakRefWithShape(shape, /*isRegistry=*/true);
        case NativeBase::Promise:
            return rtNewPromiseWithShape(shape);
        // The byte-store family (native_base.h): a zero-byte placeholder for
        // either buffer, whose body allocates the real one with this shape
        // and returns it; an uninitialized view or DataView for the body to
        // fill. Their brand is the heap kind, so no symbol is minted.
        case NativeBase::ArrayBuffer:
            return Value::fromObject(ArrayBufferHeader::create(rtHeap(), shape, 0));
        case NativeBase::SharedArrayBuffer:
            return Value::fromObject(ArrayBufferHeader::createShared(rtHeap(), shape, 0, 0));
        case NativeBase::DataView:
            return Value::fromObject(DataViewHeader::createUninitialized(rtHeap(), shape));
        case NativeBase::RegExp:
            return rtAllocateRegExp(shape);
        default:
            if (kind >= NativeBase::TypedArrayFirst && kind < NativeBase::Count) {
                const auto elementKind =
                    static_cast<ElementKind>(kind - NativeBase::TypedArrayFirst);
                return Value::fromObject(
                    TypedArrayHeader::createUninitialized(rtHeap(), shape, elementKind));
            }
            fatal("internal: unknown native base kind at construction");
    }
}

thread_local NativeReceiverScope* g_topNativeReceiver = nullptr;
// Per stack (runtime/stack_locals.h): the scopes nest with one stack's frames.
NativeReceiverScope*& topNativeReceiverRef() { return g_topNativeReceiver; }
NativeReceiverScope* noNativeReceiver() { return nullptr; }
[[maybe_unused]] const int g_topNativeReceiverLocal =
    registerStackLocalWord<NativeReceiverScope*, &topNativeReceiverRef, &noNativeReceiver>();
}  // namespace

NativeReceiverScope::NativeReceiverScope(Value receiver)
    : receiver_(receiver), prev_(g_topNativeReceiver) {
    g_topNativeReceiver = this;
}

NativeReceiverScope::~NativeReceiverScope() { g_topNativeReceiver = prev_; }

bool rtIsNativeConstructReceiver(Value v) {
    if (!v.isObject() || !g_topNativeReceiver) return false;
    return g_topNativeReceiver->receiver_.get().rawBits() == v.rawBits();
}

void rtCheckNativeBaseExtends(Rooted<Value>& base) {
    if (rtNativeBaseOf(base.get()) != NativeBase::None) return;

    // Everything below is a native whose instances are built by the runtime
    // and which this file has no allocation for. Each is refused BY NAME
    // rather than left to produce a derived instance that is an ordinary plain
    // object: `new (class extends Date)()` would answer TypeError to every one
    // of 21.4.4's members, which is a wrong answer where this is a missing one.
    //
    // The message names the SLOT the subclass would be missing, because that is
    // what a reader has to know to judge the workaround (composition holds a
    // real one; `extends` cannot).
    if (const char* name = rtIntrinsicConstructorName(base.get())) {
        // `String`, `Boolean`, `Number` and `Proxy`. `Array` never reaches
        // here — `rtNativeBaseOf` answered for it above — which is why this
        // list is a refusal and not a table of everything in that file.
        //
        // A Proxy is not a wrapper and gets its own sentence: 28.2.1.1 makes
        // its [[ProxyTarget]] and [[ProxyHandler]] the object, not slots ON an
        // ordinary object, and every internal method it has is the handler's.
        if (std::string(name) == "Proxy") {
            rtThrowTypeError("extending `Proxy` is unsupported (a Proxy IS its target and handler pair "
                             "rather than an object carrying them, so a subclass would inherit no "
                             "internal method at all)");
            return;
        }
        rtThrowTypeError(std::string("extending the native constructor `") + name +
                         "` is unsupported (its instances are the primitive WRAPPER its body builds from "
                         "the argument, not an object created from NewTarget, so a subclass's would "
                         "carry no wrapped value)");
        return;
    }
    if (rtIsDateConstructor(base.get())) {
        rtThrowTypeError("extending `Date` is unsupported (a Date's [[DateValue]] is created by the "
                         "runtime's own constructor, so a subclass's instances would not carry one)");
        return;
    }
    // `%TypedArray%` itself is subclassable in the language — `class V extends
    // TypedArray {}` is legal, and `new V()` is the TypeError 23.2.1.1 throws
    // — but bronze has no instance to allocate for it (its byte is None) and
    // the twelve views are what a program extends. Refused by name rather
    // than left to build a plain object that answers `undefined` to 23.2.3.
    if (rtIsTypedArrayIntrinsic(base.get())) {
        rtThrowTypeError("extending the abstract `%TypedArray%` is unsupported (23.2.1.1 makes its "
                         "constructor throw, so a subclass could never be instantiated; extend one of "
                         "the twelve views instead)");
        return;
    }
}

Value rtExoticSubclassPrototype(Value obj) {
    if (!obj.isObject() || obj.asObject<HeapObjectHeader>()->flags != HeapKind::Array) {
        return Value::fromUndefined();
    }
    auto* arr = obj.asObject<ArrayHeader>();
    if (!(arr->reserved & ArrayHeader::kHasCustomPrototype)) return Value::fromUndefined();
    return arr->shape ? arr->shape->prototypeValue() : Value::fromNull();
}

bool rtExoticNamedRead(Rooted<Value>& recv, StringHeader* keyHeader, Value& out) {
    if (!keyHeader) return false;
    // THE FAST PATH, and the reason this is one call rather than a chain walk
    // spliced into five member functions: an array a program has neither
    // subclassed nor written a named property on is at the bare array shape,
    // and answers here with one compare.
    if (!recv.get().isObject() || recv.get().asObject<HeapObjectHeader>()->flags != HeapKind::Array ||
        recv.get().asObject<ArrayHeader>()->isBare()) {
        return false;
    }

    const PropertyKey name = PropertyKey::forString(keyHeader);
    Rooted<Value> holder{recv.get()};
    for (uint32_t depth = 0; depth < ObjectHeader::kMaxPrototypeDepth; ++depth) {
        ObjectHeader* obj = holder.get().asObject<ObjectHeader>();
        PropertyInfo info;
        if (obj->shape && obj->shape->lookupProperty(name, info)) {
            Rooted<Value> key{Value::fromString(keyHeader)};
            // The RECEIVER is the array, so an accessor defined on a subclass
            // prototype runs against the array the program read from and not
            // against the prototype it is stored on.
            out = holder.get().asObject<ObjectHeader>()->getProp(rtHeap(), key, /*ic=*/nullptr,
                                                                 recv.slot_ptr());
            return true;
        }
        ObjectHeader* next = holder.get().asObject<ObjectHeader>()->protoAncestor(1);
        if (!next) return false;
        holder.set(Value::fromObject(next));
    }
    rtThrowTypeError("prototype chain of a native subclass instance exceeds the bounded walk");
}

}  // namespace bronze::runtime
