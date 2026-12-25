#pragma once

#include <cstdint>

#include "runtime/gc.h"
#include "runtime/string.h"
#include "runtime/value.h"

// Subclassing a native constructor (ECMA-262 10.1.13 OrdinaryCreateFromConstructor
// and 10.1.14 GetPrototypeFromConstructor), in one place.
//
// THE PROBLEM. `class MyMap extends Map {}` has to produce an object with
// [[MapData]] on it. In the specification the BASE constructor allocates:
// `Map` runs OrdinaryCreateFromConstructor(NewTarget, "%Map.prototype%",
// « [[MapData]] »), so the object is a Map, and its [[Prototype]] comes from
// NewTarget rather than from `Map` — which is what puts `MyMap.prototype` on
// the chain. The derived constructor's `this` IS that object, bound when
// `super()` returns, and the class fields initialize on it afterwards.
//
// THE MECHANISM. bronze allocates the instance ONCE, in `bronze_construct`,
// before any constructor body runs — and the function being constructed there
// is exactly NewTarget. So the only thing missing is for that one allocation
// site to know which native object to build, and the answer is a byte on the
// constructor (`FunctionHeader::native_base`) that `bronze_class_extends`
// copies down the chain as each `extends` link is made. `new MyMap()` therefore
// allocates a real Map whose [[Prototype]] is `MyMap.prototype`, hands it to
// the derived constructor as `this`, and `super()` — which is `Map`'s body run
// on that receiver — fills the entries in place instead of building a
// collection of its own and returning it.
//
// WHERE THE PROTOTYPE LIVES. A Map, a Set, the weak pair, a WeakRef, a
// FinalizationRegistry and a Promise are ORDINARY OBJECTS with internal slots,
// so each carries a shape and the [[Prototype]] is the shape's — and the
// constructor already holds the memoized root shape for its own prototype
// (`instance_shape`), which is exactly what 10.1.13 asks for and costs no
// shape per instance. An Array is the one exotic kind whose shape root is not
// its [[Prototype]]: its members are answered from a table beside the value,
// and only a subclass instance's shape is rooted at its [[Prototype]] (the bare
// root over the subclass prototype, array.h). The read path walks that chain
// before the builtin table, so a subclass method shadows a builtin one exactly
// as the chain says, and an array that is NOT a subclass stays at the bare
// array shape, which is what keeps the plain-array path free of every check
// this adds.

namespace bronze::runtime {

// The native objects a `new` can be required to allocate. `None` is every
// ordinary constructor and is deliberately zero, so a FunctionHeader that was
// merely zeroed says "ordinary".
namespace NativeBase {
enum : uint8_t {
    None = 0,
    Array,
    Map,
    Set,
    Promise,
    WeakMap,
    WeakSet,
    WeakRef,
    FinalizationRegistry,
    // The byte-store family (typed_array.h). A buffer's bytes are inline and
    // their count is a constructor ARGUMENT, so what `new` allocates for the
    // two buffer kinds is a zero-byte placeholder carrying NewTarget's
    // prototype; the body allocates the real buffer with that prototype and
    // returns it (builtin_array_buffer.cpp says why). A view and a DataView
    // are fixed-size and are allocated uninitialized, for the body to fill.
    ArrayBuffer,
    SharedArrayBuffer,
    DataView,
    // 22.2.3.2 RegExpAlloc: a RegExp header carrying NewTarget's prototype and
    // no pattern yet, for 22.2.3.3 RegExpInitialize in the body to fill.
    RegExp,
    // The twelve view kinds, one per ElementKind, in the enum's order:
    // `TypedArrayFirst + kind`.
    TypedArrayFirst,
    Count = TypedArrayFirst + 12,
};
}

// Which of the above a `new fn(...)` must allocate. Answers for an intrinsic by
// identity and for a class by the byte `extends` recorded on it, so the two
// cases a construction cares about — `new Map()` and `new (class extends Map)()`
// — arrive at the same allocation.
//
// MAY ALLOCATE. The identity half compares against `Array` and `Promise`, and
// the FIRST read of either builds it — so the caller must already hold `fn`
// in a root, or the answer is about an address the collector has just moved.
// The recorded-byte half, which is every class, returns before any of that.
uint8_t rtNativeBaseOf(Value fn);

// Record that `derived` inherits `base`'s allocation. Called by
// `bronze_class_extends` once per link, which is why nothing walks a chain.
// Both arrive rooted because reading `base`'s answer can build an intrinsic.
void rtInheritNativeBase(Rooted<Value>& derived, Rooted<Value>& base);

// Make a native constructor's STATICS reachable through `extends`.
//
// 15.7.14 step 6 gives a derived constructor the base constructor as its
// [[Prototype]], so `MyArr.of` is `Array.of` found by an ordinary walk — and
// bronze already builds that walk, along the statics chain `extends` roots at
// the base. What breaks it is that the
// global constructors answer their statics BESIDE the value, off a table keyed
// on the constructor's code pointer (`Array.of`, `Array.from`,
// `Array.isArray`), because an interned function singleton had no statics
// worth building. A subclass is a different function object with a different code
// pointer, so the table never fires for it and the walk finds nothing: a
// silent `undefined` where the language names a function.
//
// So the statics are REALIZED — written into the base as ordinary
// non-enumerable own properties — at the one moment it starts to matter, which
// is the `extends` link. `Promise` and `Map` need none of this because their
// statics are already real properties, and that is the arrangement this makes
// uniform rather than a second mechanism beside it. Idempotent, and never
// reached by a program that subclasses nothing.
//
// The function objects are the interned ones the tables hand out, so
// `MyArr.of === Array.of` — one function, two ways of reaching it.
void rtRealizeNativeStatics(Rooted<Value>& ctor);

// The instance, built with the [[Prototype]] 10.1.14 derives from `ctor` —
// which is NewTarget at every call site. ALLOCATES, so `ctor` is a root and
// the result must be rooted by the caller before anything else runs.
Value rtAllocateNativeBaseInstance(uint8_t kind, Rooted<Value>& ctor);
// The same for a construct of `target` whose NewTarget is another constructor:
// a function, a bound function or a proxy. The [[Prototype]] is the NewTarget's
// `prototype`, or the builtin's own when that is no object.
Value rtAllocateNativeBaseInstance(uint8_t kind, Rooted<Value>& target, Rooted<Value>& newTarget);

// The native object the construction CURRENTLY RUNNING allocated, held for as
// long as its constructor body — and every derived body above it — is on the
// stack. `bronze_construct` pushes one; a native constructor body asks whether
// its receiver IS it.
//
// This is what tells `Map`'s body "the object you must fill is the one you were
// handed" apart from "a program called `Map.call(someMap)`", which 24.1.1.1
// step 1 makes a TypeError. An identity compare against a thread-local answers
// it exactly, and deliberately NOT `NewTargetScope`: the inline dynamic-call
// path in generated code skips that scope's push whenever the module reads no
// `new.target`, so `bronze_get_new_target` is the only observer it is sound
// for, and a second observer would read a stale target on that path.
struct NativeReceiverScope {
    Rooted<Value> receiver_;
    NativeReceiverScope* prev_{nullptr};
    explicit NativeReceiverScope(Value receiver);
    ~NativeReceiverScope();
};

// Is `v` the object the running construction allocated? False for undefined,
// so a plain call — which has no receiver at all — never matches.
bool rtIsNativeConstructReceiver(Value v);

// THE OTHER BUILTINS build an object of their own instead of filling the
// receiver: a Function's comes from the host's compiler, a Date and the three
// primitive wrappers hold their data from the moment they exist. `super()` in a
// subclass of one, and `Reflect.construct` of one with another NewTarget, take
// that object for `this` and give it the [[Prototype]] the receiver was
// allocated with, which is NewTarget's.

// Constructs `ctor` when it is a builtin whose body, called on a receiver,
// would answer as if it had been called as a function: `Date` (a string) and
// `String`, `Number`, `Boolean` (a primitive). False for any other.
bool rtConstructValueBuiltin(Value ctor, uint32_t argc, const uint64_t* argv, Value& out);

// `made`, the object the builtin `ctor` built while `receiver` was the instance
// a construction allocated: when it still has the builtin's own prototype and
// the receiver has another, it gets the receiver's. An object the builtin gave
// a prototype of its own choosing is left alone.
void rtAdoptReceiverPrototype(Rooted<Value>& ctor, Rooted<Value>& receiver, Rooted<Value>& made);

// `class D extends Proxy` is a TypeError at the definition (15.7.14 step 8.h):
// `Proxy` has no `prototype` property, and bronze's constructor object is given
// one by the generic path. Every other builtin can be extended.
void rtCheckNativeBaseExtends(Rooted<Value>& base);

// The [[Prototype]] a subclass instance of an array carries, or `undefined`.
// `Object.getPrototypeOf` and the property path both ask.
Value rtExoticSubclassPrototype(Value obj);

// Read `key` off the ordinary half — own properties first, then the chain above
// them. True when the name was found anywhere on it, which is the only answer
// separating "the subclass defines this" from "the builtin table is the
// answer"; a stored `undefined` is a real property and must not fall through.
// `recv` is the receiver an accessor found on the chain is run against, so a
// getter on a subclass prototype sees the array and not the prototype.
bool rtExoticNamedRead(Rooted<Value>& recv, StringHeader* keyHeader, Value& out);

}  // namespace bronze::runtime
