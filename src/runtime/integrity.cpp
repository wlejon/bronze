// SetIntegrityLevel and TestIntegrityLevel (ECMA-262 7.3.14, 7.3.15), and the
// six `Object` members that are them.
//
// The operation is one algorithm over "the object's own properties", and every
// receiver kind bronze has stores those differently — a plain object in its
// shape and slots, an array in its element block, a function in a side object
// and a `prototype` slot. So the file is organised by that question and not by
// the six entry points: `targetOf` decides which storage is involved,
// `setIntegrity` stamps it, `testIntegrity` reads it back, and the six builtins
// are three pairs of thin wrappers over those.
//
// The house rule that shapes all of it: a kind whose level bronze cannot record
// is refused BY NAME. It is never quietly left alone, and — the part that
// matters more — the predicates are never allowed to report a state the object
// is not in. `Object.isFrozen` answering true for an array `Object.freeze` had
// silently skipped was a self-consistent lie: a program that checks before it
// writes was told the object was protected and the write still landed.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/dictionary.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/fn.h"
#include "runtime/integrity.h"
#include "runtime/iterator.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/namespace.h"
#include "runtime/regexp.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"
#include "runtime/shape_leave.h"
#include "runtime/upkeep_world.h"

namespace bronze::runtime {

namespace {

// Which of the three storage stories a receiver tells. `Refused` is a real
// answer and not an error case: it is the set of kinds that have nowhere to
// keep a level, and naming it here is what keeps every one of the six entry
// points from inventing its own opinion about a typed array. A Map, a Set and
// the weak kinds are plain objects whose contents sit in internal slots, so
// they freeze and seal the way a Date does: the level lands on the object and
// the entries, which are not properties, stay writable — 24.1.3.9 never
// consults [[Extensible]].
enum class Target {
    NotAnObject,  // 20.1.2.6 step 1 / 7.3.15 step 1: nothing to do, vacuously frozen
    Plain,
    Array,
    Function,
    // A module namespace: the one kind with no storage that is not refused,
    // because it needs none. 10.4.6.3 [[IsExtensible]] returns false for every
    // namespace and 10.4.6.5 makes every export non-configurable, so its
    // integrity state is a fact about the KIND and there is nothing a
    // dictionary would have to record.
    ModuleNamespace,
    // A Proxy, whose level is not STORED anywhere at all: every one of the six
    // members is defined over 10.5's `preventExtensions`, `isExtensible`,
    // `ownKeys`, `getOwnPropertyDescriptor` and `defineProperty` traps, so
    // each is answered by running 7.3.14 or 7.3.15 over the internal methods
    // (proxy_reflect.cpp) rather than by reading a bit. Answering from the
    // target instead would be a proxy silently bypassed, which is the one
    // thing a proxy must never be.
    Proxy,
    Refused,
};

Target targetOf(Value v) {
    if (!v.isObject()) return Target::NotAnObject;
    switch (v.asObject<HeapObjectHeader>()->flags) {
        // The byte-store family opens with an ObjectHeader and records its
        // level in its own shape like any plain object. A typed array's
        // ELEMENTS are the one thing its dictionary does not list, and the two
        // callers below answer for them by hand (10.4.5.1 reports every one
        // writable and configurable).
        case BRONZE_ABI_OBJ_FLAGS_PLAIN:
        case TypedArrayHeader::kFlags:
        case ArrayBufferHeader::kFlags:
        case DataViewHeader::kFlags:
        // A RegExp too; its header-held `lastIndex` is the one own property
        // its dictionary does not list, and `testIntegrity` answers for it.
        case RegExpHeader::kFlags:
            return Target::Plain;
        case HeapKind::Array: return Target::Array;
        case HeapKind::Function: return Target::Function;
        case ModuleNamespaceHeader::kFlags: return Target::ModuleNamespace;
        case ProxyHeader::kFlags: return Target::Proxy;
        default: return Target::Refused;
    }
}

// How many names a namespace exports, which is the only thing about one that
// varies — and it decides exactly one answer, `isFrozen`.
uint32_t namespaceExportCount(Value v) { return v.asObject<ModuleNamespaceHeader>()->count; }

// The receiver's kind for a diagnostic. The three targets above never reach
// this, so the shared namer's answers for them are unused here — what this adds
// is the one kind that is not a JS value at all.
const char* refusedKindName(Value v) {
    if (v.asObject<HeapObjectHeader>()->flags == IterRecordHeader::kFlags) {
        // Nothing hands a program one, so reaching this is a lowering bug
        // rather than something a program did.
        fatal("internal: an integrity operation on an iteration record");
    }
    return rtObjectKindName(v);
}

// What every refused kind has in common, said once: it has no side object, so
// there is nowhere for [[Extensible]] to go, and a bit invented for it would
// have to be read back by every write path that kind has.
void refuseKind(Value v, const char* operation) {
    rtThrowTypeError(std::string("unsupported: Object.") + operation + " on " + refusedKindName(v));
}

// The receiver's own NAMED properties moved to dictionary mode, which is where
// the level is recorded. Every one of the three targets keeps them in its own
// shape (heap.h carriesShape), so the owner is the receiver itself.
ObjectHeader* integrityTableOwner(Rooted<Value>& self, Target target) {
    runtime::ShapeLeaveReason why(ShapeLeave::Integrity);
    switch (target) {
        case Target::Plain:
        case Target::Array:
            ObjectHeader::toDictionary(rtArena(), self);
            return self.get().asObject<ObjectHeader>();
        case Target::Function:
            // A constructor's table statics move into its own slots first, so
            // freezing reaches them (rtPrepareFunctionOwnWrite).
            rtPrepareFunctionOwnWrite(self);
            ObjectHeader::toDictionary(rtArena(), self);
            return self.get().asObject<ObjectHeader>();
        default:
            rtThrowTypeError("integrity table asked of a receiver that has none");
            return nullptr;
    }
}

// Does this array still have an own index property? A hole is not one, so an
// array of nothing but holes has only `length` — and `length` is
// non-configurable from birth, which is why an empty array is SEALED the moment
// it stops being extensible (10.4.2 ArrayCreate).
bool hasAnyElement(const ArrayHeader* arr) {
    for (uint32_t i = 0; i < arr->length; ++i) {
        if (arr->hasElem(i)) return true;
    }
    return false;
}

// 7.3.14 steps 4 and 5 over the properties a dictionary DOES list. An accessor
// keeps its halves — there is no `writable` on one — and only stops being
// configurable, which is 10.1.6.3 read literally rather than "make everything
// read-only".
void stampEntries(Dictionary& d, bool frozen) {
    for (DictEntry& e : d.entries) {
        if (!e.live()) continue;
        if (frozen && !e.accessor && e.writable) {
            e.writable = false;
            e.frozen = true;
        }
        e.configurable = false;
    }
}

// 20.1.2.6 / 20.1.2.20 / 20.1.2.19, once. `want` is the level the operation
// asks for; the recorded level only ever RISES, because seal after freeze must
// not unfreeze and every one of these three is defined to remove capabilities.
uint64_t setIntegrity(Value receiver, IntegrityLevel want, const char* operation) {
    const Target target = targetOf(receiver);
    // 20.1.2.6 step 1 returns a non-object unchanged rather than throwing.
    if (target == Target::NotAnObject) return receiver.rawBits();
    if (target == Target::ModuleNamespace) {
        // 7.3.14 on a namespace, and every step of it has an answer here.
        // [[PreventExtensions]] (10.4.6.4) returns true with nothing to do,
        // because [[IsExtensible]] was already the constant false. Then step 5
        // defines each own key — `configurable: false` for `seal`, and
        // `configurable: false, writable: false` for `freeze`. 10.4.6.6
        // [[DefineOwnProperty]] accepts a descriptor only when it MATCHES what
        // 10.4.6.5 reports, and that says `writable: true`.
        //
        // So `seal` and `preventExtensions` succeed as no-ops, and `freeze`
        // fails — as a catchable TypeError from step 5.b.i's
        // DefinePropertyOrThrow, which is the language's own answer and not
        // bronze's "nowhere to record a level". A namespace with no exports has
        // no key for that step to reach, so it freezes vacuously.
        if (want == IntegrityLevel::Frozen && namespaceExportCount(receiver) > 0) {
            return rtThrowTypeError(
                       std::string("Cannot ") + operation +
                       " a module namespace object that has exports: 10.4.6.5 reports every "
                       "export as writable, and 10.4.6.6 accepts no descriptor that "
                       "disagrees")
                .rawBits();
        }
        return receiver.rawBits();
    }
    if (target == Target::Proxy) {
        // 7.3.14 over the internal methods: [[PreventExtensions]], then for
        // every own key a [[DefineOwnProperty]]. A false from the first is
        // 20.1.2.6 step 3's TypeError (and 20.1.2.19 step 3's, 20.1.2.20 step
        // 3's) — the language's own answer, since a trap refused.
        Rooted<Value> self{receiver};
        const bool ok = rtProxySetIntegrityLevel(self.get(), want);
        if (!ok) {
            return rtThrowTypeError(std::string("Cannot ") + operation +
                                    " a proxy whose 'preventExtensions' trap returned falsish")
                .rawBits();
        }
        return self.get().rawBits();
    }
    if (target == Target::Refused) {
        refuseKind(receiver, operation);
        return Value::fromUndefined().rawBits();
    }
    // 10.4.5.1 [[PreventExtensions]] of a view whose length can change: false.
    if (receiver.asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags &&
        !receiver.asObject<TypedArrayHeader>()->isFixedLength()) {
        return rtThrowTypeError(std::string("Cannot ") + operation +
                                " a typed array whose length can change with its buffer")
            .rawBits();
    }
    // A typed array's elements have a SPECIFIED answer: 10.4.5.3
    // [[DefineOwnProperty]] refuses any descriptor that asks an
    // integer-indexed element to stop being configurable or writable, so
    // 7.3.14's DefinePropertyOrThrow throws for both `seal` and `freeze` the
    // moment the view has one element, its step 1's [[PreventExtensions]]
    // already done. `preventExtensions` alone is ordinary (10.1.4) and falls
    // through to the dictionary below.
    if (want != IntegrityLevel::Open &&
        receiver.asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags &&
        receiver.asObject<TypedArrayHeader>()->length > 0) {
        setIntegrity(receiver, IntegrityLevel::Open, operation);
        return rtThrowTypeError(
                   std::string("Cannot ") + operation +
                   " a typed array that has elements: an integer-indexed property cannot "
                   "be made non-configurable or non-writable")
            .rawBits();
    }

    if (target == Target::Plain && want == IntegrityLevel::Frozen) {
        auto* obj = receiver.asObject<ObjectHeader>();
        if (obj->shape != nullptr && obj->shape->isDictionary() && !obj->shape->dict->extensible &&
            obj->shape->dict->level == IntegrityLevel::Frozen) {
            return receiver.rawBits();
        }
        HeapUpkeep upkeep{obj};
        if (receiver.asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN &&
            obj->shape != nullptr && maySealShared(upkeep) &&
            !rtMaybeGlobalObjectShape(obj->shape)) {
            Shape* prev = obj->shape;
            Shape* shared = rtSharedFrozenShape(rtArena(), prev);
            runtime::noteShapeLeave(prev, shared, ShapeLeave::Integrity);
            obj->shape = shared;
            return receiver.rawBits();
        }
    }

    if (target == Target::Plain && want == IntegrityLevel::Sealed) {
        auto* obj = receiver.asObject<ObjectHeader>();
        if (obj->shape != nullptr && obj->shape->isDictionary() && !obj->shape->dict->extensible &&
            (obj->shape->dict->level == IntegrityLevel::Sealed ||
             obj->shape->dict->level == IntegrityLevel::Frozen)) {
            return receiver.rawBits();
        }
        HeapUpkeep upkeep{obj};
        if (receiver.asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN &&
            obj->shape != nullptr && maySealShared(upkeep) &&
            !rtMaybeGlobalObjectShape(obj->shape)) {
            Shape* prev = obj->shape;
            Shape* shared = rtSharedSealedShape(rtArena(), prev);
            runtime::noteShapeLeave(prev, shared, ShapeLeave::Integrity);
            obj->shape = shared;
            return receiver.rawBits();
        }
    }

    Rooted<Value> self{receiver};
    ObjectHeader* owner = integrityTableOwner(self, target);
    if (!owner) return Value::fromUndefined().rawBits();
    // Frozen, its names are read-only from here on, which a cached add of one
    // of them to an object below was not made knowing.
    rtReadyTable(owner, want == IntegrityLevel::Frozen ? TableChange::Refuse : TableChange::Attributes);
    Dictionary& d = *owner->shape->dict;
    // `preventExtensions` is [[PreventExtensions]] alone: 7.3.14's steps 4 and
    // 5 belong to `seal` and `freeze`, and running them here would take
    // `configurable` off every existing property — which is precisely the
    // difference `cases/object_prototype_statics` pins by deleting one
    // afterwards.
    if (want != IntegrityLevel::Open) stampEntries(d, want == IntegrityLevel::Frozen);
    // A frozen or sealed dictionary is read-cacheable (Shape::readCacheable):
    // inline caches, the element cache and the for-in cache may name its shape
    // and keep its keys by address from here on, for as long as they like. So
    // its shape outlives the object (releaseDictionaryShape) and its keys move
    // to the arena, as a transition node's are.
    if (want == IntegrityLevel::Frozen || want == IntegrityLevel::Sealed) {
        owner->shape->immortal_dict = 1;
        for (DictEntry& e : d.entries) {
            if (StringHeader* key = e.key.string(); key && !key->isArena()) {
                e.key = PropertyKey::forString(StringHeader::internToArena(rtArena(), key));
            }
        }
    }
    d.extensible = false;
    if (static_cast<uint8_t>(want) > static_cast<uint8_t>(d.level)) d.level = want;
    if (d.notifiesGlobalReads) rtBumpGlobalReadEpoch();
    return self.get().rawBits();
}

// 7.3.15 TestIntegrityLevel. `frozen` selects between the two questions; the
// walk is one because the sealed test is the frozen one minus the writability
// half, and writing it twice is how the two would come to disagree about an
// accessor.
bool testIntegrity(Value receiver, bool frozen) {
    const Target target = targetOf(receiver);
    if (target == Target::NotAnObject) return true;  // 7.3.15 step 1: vacuously
    if (target == Target::Proxy) {
        // 7.3.15 over the internal methods: [[IsExtensible]], then
        // [[OwnPropertyKeys]] and a [[GetOwnProperty]] per key until one
        // answers "configurable" (or, for the frozen question, "writable").
        Rooted<Value> self{receiver};
        return rtProxyTestIntegrityLevel(self.get(), frozen);
    }
    if (target == Target::ModuleNamespace) {
        // 7.3.15 over 10.4.6, and nothing here is read off the object. Step 3's
        // [[IsExtensible]] is the constant false (10.4.6.3) and every own
        // property is `configurable: false` (10.4.6.5) — so a namespace is
        // SEALED from birth, with nothing having been done to it. FROZEN wants
        // every data property non-writable as well, and 10.4.6.5 says
        // `writable: true`, so the only frozen namespace is one with no export
        // to be writable. That is the same split `Object.freeze` above makes,
        // and it is why the two cannot be written independently.
        return !frozen || namespaceExportCount(receiver) == 0;
    }
    // Nothing can have made one of these non-extensible — every route is the
    // hard error above — so `false` here is the correct answer and not a guess.
    if (target == Target::Refused) return false;
    // 7.3.15 step 5-6 over a typed array's elements: 10.4.5.1 reports each
    // one configurable and writable, so a view with any is neither sealed nor
    // frozen whatever its dictionary says.
    if (receiver.asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags &&
        receiver.asObject<TypedArrayHeader>()->length > 0) {
        return false;
    }

    const Dictionary* d = rtIntegrityTable(receiver);
    // A function lockdown hardened without statics (fn.h, harden_on_write).
    if (!d && rtIsHardened(receiver)) return true;
    if (!d || d->extensible) return false;  // step 3

    // A RegExp's `lastIndex` (22.2.4.1) is an array's `length` in this
    // respect: non-configurable from birth and writable until `freeze`, so
    // it alone decides the frozen answer and never affects the sealed one.
    if (frozen && receiver.asObject<HeapObjectHeader>()->flags == RegExpHeader::kFlags &&
        d->level != IntegrityLevel::Frozen && !d->array_length_fixed) {
        return false;
    }

    if (target == Target::Array) {
        const auto* arr = receiver.asObject<ArrayHeader>();
        // `length` is an own property of every array: non-configurable from
        // birth and writable until `freeze` or a definition (10.4.2), so it
        // decides the frozen answer and never affects the sealed one.
        if (frozen && d->level != IntegrityLevel::Frozen && (!d->array_length_fixed || hasAnyElement(arr))) {
            return false;
        }
        // The elements. Non-configurable from `Sealed` up, so an array that is
        // merely non-extensible fails the sealed test as soon as it has one.
        if (!frozen && d->level == IntegrityLevel::Open && hasAnyElement(arr)) return false;
    } else if (target == Target::Function) {
        // `prototype` is the function's `length`: non-configurable and writable
        // (10.2.4), so `freeze` is the only thing that settles it. bronze
        // materialises the object lazily, which is invisible here — the
        // PROPERTY is there either way, and its attributes are what this asks.
        if (frozen && d->level != IntegrityLevel::Frozen) return false;
    }

    for (const DictEntry& e : d->entries) {
        if (!e.live()) continue;
        if (e.configurable) return false;
        if (frozen && !e.accessor && e.writable) return false;
    }
    return true;
}

}  // namespace

// Every heap kind, named as a program would say it. It lives here because this
// file already had the switch and every include it needs; what made it worth
// exporting is that a diagnostic which REFUSES a receiver has to say what the
// receiver IS, and more than one file had grown its own partial answer to that.
const char* rtObjectKindName(Value v) {
    if (!v.isObject()) fatal("internal: asked the heap kind of a value that is not an object");
    switch (v.asObject<HeapObjectHeader>()->flags) {
        case BRONZE_ABI_OBJ_FLAGS_PLAIN: return "a plain object";
        case HeapKind::Array: return "an array";
        case HeapKind::Function: return "a function";
        case TypedArrayHeader::kFlags: return "a typed array";
        case ArrayBufferHeader::kFlags: return "an ArrayBuffer";
        case DataViewHeader::kFlags: return "a DataView";
        case RegExpHeader::kFlags: return "a RegExp";
        case ModuleNamespaceHeader::kFlags: return "a module namespace object";
        default: return "this object";
    }
}

Dictionary* rtIntegrityTable(Value obj) {
    switch (targetOf(obj)) {
        case Target::Plain:
        case Target::Array:
        case Target::Function:
            break;
        default:
            return nullptr;
    }
    const ObjectHeader* owner = obj.asObject<ObjectHeader>();
    if (!owner->shape || !owner->shape->isDictionary()) return nullptr;
    return owner->shape->dict;
}

SetRefusal rtArrayElementWriteRefusalSlow(Value arrVal, uint32_t index) {
    const Dictionary* d = rtIntegrityTable(arrVal);
    if (!d) return SetRefusal::None;  // the ordinary array: open and extensible
    const bool creating = !arrVal.asObject<ArrayHeader>()->hasElem(index);
    if (creating) {
        // 10.4.2.1 step 3.f: nothing is added at or past a read-only length.
        if (d->array_length_fixed && index >= arrVal.asObject<ArrayHeader>()->length) return SetRefusal::NotExtensible;
        return d->extensible ? SetRefusal::None : SetRefusal::NotExtensible;
    }
    return d->level == IntegrityLevel::Frozen ? SetRefusal::NotWritable : SetRefusal::None;
}

bool rtArrayElementsConfigurable(Value arrVal) {
    return rtIntegrityLevel(arrVal) == IntegrityLevel::Open;
}

bool rtArrayLengthWritable(Value arrVal) {
    const Dictionary* d = rtIntegrityTable(arrVal);
    return !d || (d->level != IntegrityLevel::Frozen && !d->array_length_fixed);
}

void rtArrayFixLength(Rooted<Value>& arr) {
    ObjectHeader::toDictionary(rtArena(), arr);
    rtReadyTable(arr.get().asObject<ObjectHeader>(), TableChange::Attributes);
    arr.get().asObject<ObjectHeader>()->shape->dict->array_length_fixed = true;
}

bool rtFunctionPrototypeWritable(Value fnVal) {
    // A built-in constructor's `prototype` was never writable to begin with
    // (fn.h says which clause), so it is asked before the level: nothing has to
    // have frozen `Object` for `Object.prototype = 5` to be refused.
    if (fnVal.asObject<FunctionHeader>()->prototype_readonly) return false;
    if (fnVal.asObject<FunctionHeader>()->harden_on_write) return false;
    return rtIntegrityLevel(fnVal) != IntegrityLevel::Frozen;
}

void rtFreezeObject(Value receiver) {
    setIntegrity(receiver, IntegrityLevel::Frozen, "freeze");
}

// A function with no statics that lockdown may leave at its shared shape: not a
// constructor whose statics a C table answers (freezing one moves them to its
// own slots, which is how they come to be frozen).
static bool hardensDeferred(Value v) {
    if (v.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return false;
    const auto* fn = v.asObject<FunctionHeader>();
    return !fn->hasOwnStatics() && !rtIntrinsicConstructorHasTableStatics(v);
}

void rtHarden(Value receiver) {
    if (!receiver.isObject()) return;
    // Hundreds of intrinsic functions, each of which a dictionary shape of its
    // own would take off the statics-less paths for good
    // (`hasOwnProperty.call(o, k)` was 4.8 times the instructions after
    // lockdown): the function is marked instead, and frozen the first time it
    // is readied for an own write (fn.h, harden_on_write).
    if (hardensDeferred(receiver)) {
        receiver.asObject<FunctionHeader>()->harden_on_write = true;
        return;
    }
    rtHardenNow(receiver);
}

void rtHardenNow(Value receiver) {
    if (!receiver.isObject()) return;
    Rooted<Value> self{receiver};
    setIntegrity(self.get(), IntegrityLevel::Frozen, "freeze");
    Dictionary* d = rtIntegrityTable(self.get());
    if (!d) {
        fatal((std::string("lockdown: cannot record the integrity level of ") +
               rtObjectKindName(self.get()))
                  .c_str());
    }
    d->hardened = true;
    d->hardened_as = d;
}

bool rtIsHardened(Value receiver) {
    if (receiver.isObject() && receiver.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
        receiver.asObject<FunctionHeader>()->harden_on_write) {
        return true;
    }
    const Dictionary* d = rtIntegrityTable(receiver);
    return d && d->hardened;
}

// The program closing an intrinsic itself, which ends its realm's additions
// to it (intrinsic_additions.h).
uint64_t rtObjectFreeze(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    rtIntrinsicAdditionsClose(args[0]);
    return setIntegrity(args[0], IntegrityLevel::Frozen, "freeze");
}

uint64_t rtObjectSeal(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    if (argc >= 1) {
        const Value recv(argv[0]);
        if (recv.isObject() && recv.asObject<HeapObjectHeader>()->flags == BRONZE_ABI_OBJ_FLAGS_PLAIN) {
            auto* obj = recv.asObject<ObjectHeader>();
            if (obj->shape != nullptr) {
                if (obj->shape->isDictionary() && !obj->shape->dict->extensible &&
                    (obj->shape->dict->level == IntegrityLevel::Sealed ||
                     obj->shape->dict->level == IntegrityLevel::Frozen)) {
                    return recv.rawBits();
                }
                HeapUpkeep upkeep{obj};
                if (maySealShared(upkeep) &&
                    !rtMaybeGlobalObjectShape(obj->shape)) {
                    rtIntrinsicAdditionsClose(recv);
                    Shape* prev = obj->shape;
                    Shape* shared = rtSharedSealedShape(rtArena(), prev);
                    runtime::noteShapeLeave(prev, shared, ShapeLeave::Integrity);
                    obj->shape = shared;
                    return recv.rawBits();
                }
            }
        }
    }
    RootedArgs args(argc, argv);
    rtIntrinsicAdditionsClose(args[0]);
    return setIntegrity(args[0], IntegrityLevel::Sealed, "seal");
}

// 20.1.2.19. `preventExtensions` asks for the extensibility bit alone, so the
// level it wants is `Open`: a sealed object that is prevented again must stay
// sealed, which the monotone rule in setIntegrity already says.
uint64_t rtObjectPreventExtensions(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    rtIntrinsicAdditionsClose(args[0]);
    return setIntegrity(args[0], IntegrityLevel::Open, "preventExtensions");
}

uint64_t rtObjectIsFrozen(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    return Value::fromBool(testIntegrity(args[0], /*frozen=*/true)).rawBits();
}

uint64_t rtObjectIsSealed(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    return Value::fromBool(testIntegrity(args[0], /*frozen=*/false)).rawBits();
}

// 20.1.2.16. Step 1 answers `false` for a non-object — the only one of the six
// whose primitive case is not the vacuous `true`, because a primitive cannot
// have properties added to it.
uint64_t rtObjectIsExtensible(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    const Target target = targetOf(args[0]);
    if (target == Target::NotAnObject) return Value::fromBool(false).rawBits();
    // 10.4.6.3 [[IsExtensible]] "return false" — no steps, no slot, no
    // condition. A namespace is the one object whose answer is fixed by its
    // kind, which is exactly why it needs no place to record one.
    if (target == Target::ModuleNamespace) return Value::fromBool(false).rawBits();
    if (target == Target::Proxy) {
        // 10.5.3 [[IsExtensible]]: the `isExtensible` trap, checked against
        // the target's own answer.
        Rooted<Value> self{args[0]};
        const bool extensible = rtProxyIsExtensible(self.get());
        return Value::fromBool(extensible).rawBits();
    }
    if (target == Target::Refused) return Value::fromBool(true).rawBits();
    return Value::fromBool(rtIsExtensible(args[0])).rawBits();
}

bool rtIsExtensibleOf(Rooted<Value>& obj) {
    switch (targetOf(obj.get())) {
        case Target::NotAnObject: return false;
        case Target::ModuleNamespace: return false;
        case Target::Proxy: return rtProxyIsExtensible(obj.get());
        case Target::Refused: return true;
        case Target::Plain:
        case Target::Array:
        case Target::Function: return rtIsExtensible(obj.get());
    }
    return true;
}

}  // namespace bronze::runtime
