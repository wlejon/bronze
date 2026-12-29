// The WRITE side of the property descriptor: 10.1.6.3 [[DefineOwnProperty]]
// and 10.4.2.1's array variant over a descriptor builtin_object_descriptor.cpp
// has already decoded, and the two `Object` members and the one ABI entry
// point defined over it — `defineProperty`, `defineProperties`, and the
// compile-time-decoded `bronze_define_own_attr` the lowering emits for a
// literal batch.
//
// The apply keeps an object in SHAPE-land whenever the descriptor can be
// represented there — a shape carries all four attributes, and transitions
// match on the full tuple, so `Object.defineProperty` in a hot constructor
// (three.js Object3D does exactly this) no longer costs every later property
// access its inline cache. Dictionary mode remains the escape for what a
// shared shape cannot express: redescribing attributes on one object of many,
// and the delete-shaped history it has always owned.
//
// The RESULT of every apply is the boolean [[DefineOwnProperty]] answers, not
// a throw: the two members defined over it disagree about what a refusal means
// (20.1.2.4 raises, 28.1.3 returns false). `throwOnRefusal` chooses which of
// the two a call is; the errors of the DECODE are raised by the decode.
#include "runtime/builtin_object.h"
#include "runtime/upkeep_world.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object_descriptor_internal.h"
#include "runtime/dictionary.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/integrity.h"
#include "runtime/intrinsic_additions.h"
#include "runtime/rt_replaceable_builtins.h"
#include "runtime/map.h"
#include "runtime/object.h"
#include "runtime/property_define.h"
#include "runtime/property_write_world.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

using namespace descriptor_internal;

namespace {

// A key as text, for a diagnostic. `Symbol(desc)` for a symbol, which is the
// only spelling one has (20.4.3.3.1) and is not a conversion a program could
// have performed itself.
std::string keyText(PropertyKey key) {
    return key.isSymbol() ? rtSymbolDescriptiveString(key.toValue()) : rtUtf8Chars(key.string());
}

// The entry `name` names, after the object has been moved to dictionary mode.
// Null only for a name that is not an own property.
DictEntry* entryOf(Value objVal, PropertyKey name) {
    auto* obj = objVal.asObject<ObjectHeader>();
    if (!obj->shape || !obj->shape->isDictionary()) return nullptr;
    return obj->shape->dict->find(name);
}

// A [[DefineOwnProperty]] that REFUSED. 20.1.2.4 `Object.defineProperty` turns
// the refusal into a TypeError (step 4 is `DefinePropertyOrThrow`); 28.1.3
// `Reflect.defineProperty` returns the boolean instead and must not throw for
// it. So a refusal is a VALUE here and becomes a throw only at the entry point
// that asked for one.
bool refuseDefine(bool throwOnRefusal, const std::string& message) {
    if (throwOnRefusal) rtThrowTypeError(message);
    return false;
}

}  // namespace

namespace {

// Defining a property of an ordinary object (property_define.h): the receiver,
// whose own shape or table holds the properties (a function's statics, an
// array's named ones), its key and what the descriptor holds.
struct DefineWorld : NamedWriteWorld {
    using Done = bool;
    struct Own : NamedWriteWorld::Own {
        bool enumerable = false;
        bool configurable = false;
    };

    Rooted<Value>& target;
    Rooted<Value>& key;
    const DecodedDescriptor& d;
    Rooted<Value>& value;
    Rooted<Value>* getter;  // null for a descriptor that never has one
    Rooted<Value>* setter;
    bool throwOnRefusal;
    InlineCache* ic;

    bool own(Shape s, Own& out) const {
        PropertyInfo info;
        if (!s->lookupProperty(name, info)) return false;
        static_cast<NamedWriteWorld::Own&>(out) = {info.slot, info.accessor, info.writable, info.frozen};
        out.enumerable = info.enumerable;
        out.configurable = info.configurable;
        return true;
    }
    // A sealed shape's properties are not configurable, so a site has no entry
    // for one.
    bool storeCacheable(Shape s) const noexcept { return !s->isDictionary(); }

    bool sameValue(Object o, uint32_t slot) const { return bronze::sameValue(o->getSlot(slot), value.get()); }
    bool sameGetter(Object o, uint32_t slot) const { return bronze::sameValue(o->getSlot(slot), getter->get()); }
    bool sameSetter(Object o, uint32_t slot) const { return bronze::sameValue(o->getSlot(slot + 1), setter->get()); }

    ObjectHeader* object() const { return target.get().asObject<ObjectHeader>(); }
    PropertyKey liveKey() const { return PropertyKey::fromValue(key.get()); }

    Done addValue(Object, bool writable, bool enumerable, bool configurable) const {
        SetRefusal refusal = SetRefusal::None;
        object()->setProp(rtHeap(), rtArena(), key, value, ic, enumerable, /*defineOwn=*/true, /*receiver=*/nullptr,
                          &refusal, writable, configurable);
        if (refusal != SetRefusal::None) fatal("internal: a new property refused after all");
        return true;
    }
    Done addPair(Object, bool enumerable, bool configurable) const {
        ObjectHeader::defineAccessor(rtHeap(), rtArena(), target, key, *getter, *setter, enumerable, configurable);
        return true;
    }

    void foundValue(Object o, const Own& own) const {
        object()->notePrototypeSlotOverwrite(own.slot);
        if (ic && definedIsCacheable(*this, o, own)) ic->fillForStore(object()->shape, own.slot);
    }
    Done store(Object, uint32_t slot) const {
        object()->setSlot(slot, value.get());
        return true;
    }
    Done storePair(Object, uint32_t slot) const {
        // What trusts a prototype's getter asks the epoch alone.
        if (object()->shape->used_as_prototype) bumpProtoMutationEpoch();
        if (d.hasGet) object()->setSlot(slot, getter->get());
        if (d.hasSet) object()->setSlot(slot + 1, setter->get());
        return true;
    }
    Done leaveAsIs(Object) const { return true; }

    // A shape speaks for every object at it, so an object with a property of
    // other attributes than its shape says gets a table.
    Done becomeValue(Object o, const Own& own, bool kept, bool writable, bool enumerable, bool configurable) const {
        Rooted<Value> held{d.hasValue ? value.get() : kept ? o->getSlot(own.slot) : Value::fromUndefined()};
        ObjectHeader::toDictionary(rtArena(), target);
        uint32_t slot = 0;
        ObjectHeader* live = ObjectHeader::dictDefine(rtHeap(), rtArena(), target, liveKey(), enumerable,
                                                      /*accessor=*/false, slot, configurable);
        if (d.hasValue) live->notePrototypeSlotOverwrite(slot);
        live->setSlot(slot, held.get());
        // A cached add of this name below here was one because nothing refused it.
        if (!writable && entryOf(target.get(), liveKey())->writable) rtReadyTable(live, TableChange::Refuse);
        entryOf(target.get(), liveKey())->writable = writable;
        return true;
    }
    Done becomePair(Object o, const Own& own, bool kept, bool enumerable, bool configurable) const {
        Rooted<Value> get{d.hasGet ? getter->get() : kept ? o->getSlot(own.slot) : Value::fromUndefined()};
        Rooted<Value> set{d.hasSet ? setter->get() : kept ? o->getSlot(own.slot + 1) : Value::fromUndefined()};
        ObjectHeader::toDictionary(rtArena(), target);
        uint32_t slot = 0;
        ObjectHeader* live = ObjectHeader::dictDefine(rtHeap(), rtArena(), target, liveKey(), enumerable,
                                                      /*accessor=*/true, slot, configurable);
        if (live->shape->used_as_prototype) bumpProtoMutationEpoch();
        live->setSlot(slot, get.get());
        live->setSlot(slot + 1, set.get());
        return true;
    }

    // A value defined on a frozen intrinsic is the realm's addition
    // (intrinsic_additions.h, rt_replaceable_builtins.h).
    bool value_only() const { return !d.hasGet && !d.hasSet; }
    Done refuseClosed(Object) const {
        if (value_only() && rtIntrinsicAdditionSet(object(), liveKey(), value.get())) return true;
        return refuseDefine(throwOnRefusal, "Cannot define property " + keyText(liveKey()) + ", object is not extensible");
    }
    Done refuseChange(Object) const {
        if (d.hasValue && rtReplaceBuiltinOnWrite(object(), liveKey(), value.get())) return true;
        return refuseDefine(throwOnRefusal, "Cannot redefine property: " + keyText(liveKey()));
    }
};

// The descriptor of 7.3.6 CreateDataProperty.
constexpr DecodedDescriptor kValueAndEveryAttribute{.hasValue = true,
                                                    .hasWritable = true,
                                                    .hasEnumerable = true,
                                                    .hasConfigurable = true,
                                                    .wantWritable = true,
                                                    .wantEnumerable = true,
                                                    .wantConfigurable = true};

}  // namespace

// 10.1.6.3 over a descriptor that is already decoded. The answer is
// [[DefineOwnProperty]]'s: a refusal throws only where `throwOnRefusal` says so
// (20.1.2.4 raises it, 28.1.3 returns false). `ic` is the entry of the site of
// a literal or a field, or null.
static bool defineOrdinary(Rooted<Value>& target, PropertyKey name, const DecodedDescriptor& d, Rooted<Value>& value,
                           Rooted<Value>* getter, Rooted<Value>* setter, bool throwOnRefusal, InlineCache* ic) {
    Rooted<Value> key{name.toValue()};
    // A definition on a global object: a builtin's or a host global's binding
    // redefined is the program's from now on, and the cached bare-name reads
    // and writes (rt_global_cache.cpp) are retired, since a property's
    // attributes may change in place.
    if (auto* obj = target.get().asObject<ObjectHeader>(); obj->shape && rtMaybeGlobalObjectShape(obj->shape)) {
        rtNoteGlobalObjectWrite(obj, name);
        rtBumpGlobalReadEpoch();
    }
    const PropertyKey live = PropertyKey::fromValue(key.get());
    DefineWorld world{{{}, live}, target, key, d, value, getter, setter, throwOnRefusal, ic};
    return defineProperty(world, static_cast<const ObjectHeader*>(target.get().asObject<ObjectHeader>()), d);
}

static bool applyDecodedDescriptor(Rooted<Value>& target, PropertyKey name, const DecodedDescriptor& d,
                                   Rooted<Value>& value, Rooted<Value>& getter, Rooted<Value>& setter,
                                   bool throwOnRefusal) {
    return defineOrdinary(target, name, d, value, &getter, &setter, throwOnRefusal, /*ic=*/nullptr);
}

// ECMA-262 10.4.2.1, an ARRAY's [[DefineOwnProperty]], over a decoded
// descriptor. Three own-property stories, and only the last is ordinary:
//
//  - `length` is 10.4.2.4 ArraySetLength: the value is converted and checked
//    (the RangeError) before anything else, the shrink deletes the elements
//    above it, and `Object.freeze` is the only thing that has ever made it
//    non-writable. It is non-configurable and non-enumerable from birth, so a
//    descriptor asking for either is 10.1.6.3's refusal.
//  - an ELEMENT is a value in a dense block, not a descriptor. Its attributes
//    are all true, and the array's integrity level changes all of them at
//    once (integrity.h). A descriptor that agrees with what the element has
//    is a value write, and one that asks a sealed or frozen array to restore
//    an attribute is the TypeError 10.1.6.3 gives. One that would leave one
//    element with an attribute the others do not have — a non-enumerable
//    index, a non-writable one, an accessor — makes it an EXOTIC element
//    (rt_array_exotic.cpp), a named property of the array under its index
//    key over which the ordinary algorithm below decides.
//  - anything else lives in the side object, which is an ordinary shape and
//    takes the ordinary algorithm — and carries the array's integrity level,
//    so a frozen array refuses a new named property there.
static bool applyArrayDescriptor(Rooted<Value>& self, PropertyKey name,
                                 const DecodedDescriptor& d, Rooted<Value>& value,
                                 Rooted<Value>& getter, Rooted<Value>& setter,
                                 bool throwOnRefusal) {
    const bool accessor = d.hasGet || d.hasSet;
    uint32_t index = 0;
    bool isLength = false;
    bool isIndex = false;
    if (name.isString()) {
        const std::string key = rtUtf8Chars(name.string());
        isLength = key == "length";
        isIndex = !isLength && rtIsIntegerLikeKey(key, index);
    }

    if (isLength) {
        // The value is made a length, or a RangeError, before the rest is checked.
        if (d.hasValue) value.set(Value::fromDouble(static_cast<double>(rtArrayLengthFrom(value.get()))));
        if (accessor || (d.hasConfigurable && d.wantConfigurable) ||
            (d.hasEnumerable && d.wantEnumerable)) {
            return refuseDefine(throwOnRefusal, "Cannot redefine property: length");
        }
        if (d.hasWritable && d.wantWritable && !rtArrayLengthWritable(self.get())) {
            return refuseDefine(throwOnRefusal, "Cannot redefine property: length");
        }
        SetRefusal refusal = SetRefusal::None;
        if (d.hasValue) refusal = rtArraySetLength(self, value.get(), /*define=*/true);
        // Step 17.d: read-only even when an element stopped the shrink short.
        if (d.hasWritable && !d.wantWritable) rtArrayFixLength(self);
        if (refusal != SetRefusal::None) {
            return refuseDefine(throwOnRefusal, "Cannot redefine property: length");
        }
        return true;
    }

    if (isIndex) {
        // An element with attributes of its own — an accessor, or one the
        // descriptor takes an attribute away from — is an EXOTIC element: the
        // array's dictionary holds it under this key, and the block a hole
        // (rt_array_exotic.cpp). The ordinary algorithm then decides the
        // define over that entry, every refusal of 10.1.6.3 included.
        PropertyInfo exotic;
        if (rtArrayExoticEntry(self.get(), index, exotic)) {
            return applyDecodedDescriptor(self, name, d, value, getter, setter, throwOnRefusal);
        }
        auto* arr = self.get().asObject<ArrayHeader>();
        if (arr->hasElem(index)) {
            const bool writable =
                rtArrayElementWriteRefusal(self.get(), index) == SetRefusal::None;
            const bool configurable = rtArrayElementsConfigurable(self.get());
            // An attribute the element has that the descriptor would take
            // away, or a change to an accessor: the element moves, as it is,
            // into an exotic one, over which the ordinary algorithm decides
            // (a non-configurable one refusing the accessor, say).
            if (accessor || (d.hasEnumerable && !d.wantEnumerable) ||
                (d.hasWritable && !d.wantWritable && writable) ||
                (d.hasConfigurable && !d.wantConfigurable && configurable)) {
                rtArrayMakeExotic(self, index);
                return applyDecodedDescriptor(self, name, d, value, getter, setter, throwOnRefusal);
            }
            // One it lacks that the descriptor would restore is 10.1.6.3
            // step 4's refusal over a non-configurable property.
            if ((d.hasWritable && d.wantWritable && !writable) ||
                (d.hasConfigurable && d.wantConfigurable && !configurable)) {
                return refuseDefine(throwOnRefusal, "Cannot redefine property: " + keyText(name));
            }
            if (d.hasValue) {
                if (!writable) {
                    // 4.e: a frozen element still accepts a redefinition that
                    // changes nothing.
                    if (!sameValue(arr->getElem(index), value.get())) {
                        return refuseDefine(throwOnRefusal,
                                            "Cannot redefine property: " + keyText(name));
                    }
                    return true;
                }
                arr->setElem(rtHeap(), index, value);
            }
            return true;
        }
        if (rtArrayElementWriteRefusal(self.get(), index) == SetRefusal::NotExtensible) {
            return refuseDefine(throwOnRefusal, "Cannot define property, object is not extensible");
        }
        // A NEW element: 10.1.6.3 step 2 completes every absent attribute to
        // false, so anything but a writable, enumerable, configurable data
        // element is an exotic one, past whose index `length` then grows
        // (10.4.2.1 step 3.h).
        if (accessor || !(d.hasWritable && d.wantWritable && d.hasEnumerable && d.wantEnumerable &&
                          d.hasConfigurable && d.wantConfigurable)) {
            // The length first, through ArraySetLength's own test of what the
            // heap can hold (the holes below the index are stored), so a
            // length that does not fit throws its RangeError with nothing
            // defined.
            if (index >= self.get().asObject<ArrayHeader>()->length) {
                rtArraySetLength(self, Value::fromDouble(static_cast<double>(index) + 1.0));
            }
            rtArrayMakeExotic(self, index);
            return applyDecodedDescriptor(self, name, d, value, getter, setter, throwOnRefusal);
        }
        Rooted<Value> stored{d.hasValue ? value.get() : Value::fromUndefined()};
        self.get().asObject<ArrayHeader>()->setElem(rtHeap(), index, stored);
        return true;
    }

    return applyDecodedDescriptor(self, name, d, value, getter, setter, throwOnRefusal);
}

// 6.2.6.4 FromPropertyDescriptor over a DECODED descriptor: a fresh ordinary
// object carrying exactly the fields the descriptor HAS, in the
// specification's field order. 10.5.6 step 9 hands a `defineProperty` trap
// this rather than the program's own descriptor object, so a trap sees the
// six-field shape and nothing the caller's object carried besides.
static Value descriptorObjectOf(const DecodedDescriptor& d, Rooted<Value>& value,
                                Rooted<Value>& getter, Rooted<Value>& setter) {
    Rooted<Value> out{Value(bronze_create_object())};
    Rooted<Value> flag{Value::fromUndefined()};
    if (d.hasValue) putField(out, "value", value);
    if (d.hasWritable) {
        flag.set(Value::fromBool(d.wantWritable));
        putField(out, "writable", flag);
    }
    if (d.hasGet) putField(out, "get", getter);
    if (d.hasSet) putField(out, "set", setter);
    if (d.hasEnumerable) {
        flag.set(Value::fromBool(d.wantEnumerable));
        putField(out, "enumerable", flag);
    }
    if (d.hasConfigurable) {
        flag.set(Value::fromBool(d.wantConfigurable));
        putField(out, "configurable", flag);
    }
    return out.get();
}

// 10.4.5.3 [[DefineOwnProperty]] on a typed array, for the NUMERIC half of
// its keys. A valid index takes a data descriptor whose attributes do not
// contradict the element's fixed `{ writable, enumerable, configurable: true }`
// and stores the value (step 1.b.iv-ix); an accessor, or any attribute set to
// false, is refused; an invalid index is refused outright (1.b.i). Returns
// false with `answered` clear for a name, which the shape then takes.
static bool applyTypedArrayDescriptor(Rooted<Value>& self, PropertyKey name,
                                      const DecodedDescriptor& d, Rooted<Value>& value,
                                      bool throwOnRefusal, bool& answered) {
    answered = false;
    if (!name.isString()) return false;
    const std::string key = rtUtf8Chars(name.string());
    uint32_t index = 0;
    const bool isIndex = rtIsIntegerLikeKey(key, index);
    if (!isIndex && !rtIsCanonicalNumericString(key)) return false;
    answered = true;
    if (!isIndex || index >= self.get().asObject<TypedArrayHeader>()->length) {
        return refuseDefine(throwOnRefusal, "Cannot define property " + key +
                                                ": a typed array has no such element");
    }
    if (d.hasGet || d.hasSet || (d.hasConfigurable && !d.wantConfigurable) ||
        (d.hasEnumerable && !d.wantEnumerable) || (d.hasWritable && !d.wantWritable)) {
        return refuseDefine(throwOnRefusal, "Cannot redefine property: " + key);
    }
    if (d.hasValue) {
        rtTypedArraySetElement(self, index, value.get());
    }
    return true;
}

// 10.1.6.3 over a RegExp's `lastIndex` (22.2.3.2: { writable: true,
// enumerable: false, configurable: false }, held in the header). A descriptor
// that contradicts the fixed two attributes, or an accessor, is refused; a
// value is stored; on a non-writable one only a SameValue restatement passes.
static bool applyRegExpDescriptor(Rooted<Value>& self, PropertyKey name,
                                  const DecodedDescriptor& d, Rooted<Value>& value,
                                  bool throwOnRefusal, bool& answered) {
    answered = false;
    if (!name.isString() || rtUtf8Chars(name.string()) != "lastIndex") return false;
    answered = true;
    if (d.hasGet || d.hasSet || (d.hasConfigurable && d.wantConfigurable) ||
        (d.hasEnumerable && d.wantEnumerable)) {
        return refuseDefine(throwOnRefusal, "Cannot redefine property: lastIndex");
    }
    if (!rtRegExpLastIndexWritable(self.get())) {
        if ((d.hasWritable && d.wantWritable) ||
            (d.hasValue && !sameValue(value.get(), rtRegExpLastIndexValue(self.get())))) {
            return refuseDefine(throwOnRefusal, "Cannot redefine property: lastIndex");
        }
        return true;
    }
    if (d.hasValue) rtRegExpRestoreLastIndex(self.get(), value.get());
    if (d.hasWritable && !d.wantWritable) rtRegExpFixLastIndex(self);
    return true;
}

// 10.4.3.2 over a String wrapper's own keys, its characters and `length`: each
// is fixed, { writable: false, configurable: false } and enumerable only for a
// character, so a descriptor passes only when it restates what is there.
static bool applyStringWrapperDescriptor(Rooted<Value>& self, PropertyKey name,
                                         const DecodedDescriptor& d, Rooted<Value>& value,
                                         bool throwOnRefusal, bool& answered) {
    answered = false;
    if (!name.isString()) return false;
    const std::string key = rtUtf8Chars(name.string());
    Value own;
    if (!rtStringExoticOwnProperty(self.get(), key, own)) return false;
    answered = true;
    if (d.hasGet || d.hasSet || (d.hasConfigurable && d.wantConfigurable) ||
        (d.hasEnumerable && d.wantEnumerable != (key != "length")) || (d.hasWritable && d.wantWritable) ||
        (d.hasValue && !sameValue(value.get(), own))) {
        return refuseDefine(throwOnRefusal, "Cannot redefine property: " + key);
    }
    return true;
}

static bool applyFunctionDescriptor(Rooted<Value>& self, PropertyKey name,
                                    const DecodedDescriptor& d, Rooted<Value>& value,
                                    bool throwOnRefusal, bool& answered) {
    answered = false;
    if (!name.isString() || rtUtf8Chars(name.string()) != "prototype" ||
        !self.get().asObject<FunctionHeader>()->hasPrototypeProperty()) {
        return false;
    }
    answered = true;
    if (d.hasGet || d.hasSet || (d.hasConfigurable && d.wantConfigurable) ||
        (d.hasEnumerable && d.wantEnumerable)) {
        return refuseDefine(throwOnRefusal, "Cannot redefine property: prototype");
    }
    rtEnsureFunctionPrototype(self);
    const bool writable = rtFunctionPrototypeWritable(self.get());
    if (!writable) {
        if ((d.hasWritable && d.wantWritable) ||
            (d.hasValue &&
             !sameValue(value.get(), self.get().asObject<FunctionHeader>()->prototype))) {
            return refuseDefine(throwOnRefusal, "Cannot redefine property: prototype");
        }
        return true;
    }
    if (d.hasValue) {
        auto* fn = self.get().asObject<FunctionHeader>();
        fn->prototype = value.get();
        fn->prototype_assigned = true;
        if (value.get().isObject()) {
            fn->instance_shape = rtNewProgramRootShape(value.get(), rtInstanceInlineSlots(fn));
        } else {
            fn->instance_shape = nullptr;
            fn->construct_vetted = false;
        }
        runtime::rtForgetInstanceofCells();
    }
    if (d.hasWritable && !d.wantWritable) {
        self.get().asObject<FunctionHeader>()->prototype_readonly = true;
    }
    return true;
}

// 10.4.6.7: a namespace takes a definition that says of an own property what is
// already so, and no other.
static bool applyNamespaceDescriptor(Rooted<Value>& self, PropertyKey name, const DecodedDescriptor& d,
                                     Rooted<Value>& value, bool throwOnRefusal) {
    Rooted<Value> key{name.toValue()};
    OwnPropertyDetail own;
    if (!rtOwnPropertyOf(self, key.get(), own)) {
        return refuseDefine(throwOnRefusal, "Cannot define property, object is not extensible");
    }
    if (d.hasGet || d.hasSet || (d.hasConfigurable && d.wantConfigurable) ||
        (d.hasEnumerable && d.wantEnumerable != own.enumerable) ||
        (d.hasWritable && d.wantWritable != own.writable) || (d.hasValue && !sameValue(value.get(), own.value))) {
        return refuseDefine(throwOnRefusal, "Cannot redefine property: " + keyText(PropertyKey::fromValue(key.get())));
    }
    return true;
}

// 10.1.6.3, 10.4.2.1, 10.4.5.3 or 10.5.6, by the receiver's kind, over a table
// the receiver keeps somewhere: a function's own shape, an array's three
// stories above, a typed array's elements, a RegExp's `lastIndex`, a proxy's
// `defineProperty` trap, everything else its own shape.
static bool applyToReceiver(Rooted<Value>& self, PropertyKey name, const DecodedDescriptor& d,
                            Rooted<Value>& value, Rooted<Value>& getter, Rooted<Value>& setter,
                            bool throwOnRefusal) {
    const uint16_t kind = self.get().asObject<HeapObjectHeader>()->flags;
    if (kind == HeapKind::ModuleNamespace) return applyNamespaceDescriptor(self, name, d, value, throwOnRefusal);
    if (kind == HeapKind::Array) {
        return applyArrayDescriptor(self, name, d, value, getter, setter, throwOnRefusal);
    }
    if (kind == HeapKind::TypedArray) {
        bool answered = false;
        const bool ok = applyTypedArrayDescriptor(self, name, d, value, throwOnRefusal, answered);
        if (answered) return ok;
    }
    if (Value data; kind == HeapKind::Plain && rtStringWrapperData(self.get(), data)) {
        // The key may be a heap string, and the question can allocate.
        Rooted<Value> keyRoot{name.toValue()};
        bool answered = false;
        const bool ok = applyStringWrapperDescriptor(self, name, d, value, throwOnRefusal, answered);
        if (answered) return ok;
        name = PropertyKey::fromValue(keyRoot.get());
    }
    if (kind == HeapKind::RegExp) {
        bool answered = false;
        const bool ok = applyRegExpDescriptor(self, name, d, value, throwOnRefusal, answered);
        if (answered) return ok;
    }
    if (kind == HeapKind::Proxy) {
        // The key as an ordinary heap string for the trap to hold, not the
        // arena's interned one.
        Rooted<Value> key{name.isSymbol() ? name.toValue() : rtKeyAsValue(name.string())};
        Rooted<Value> desc{descriptorObjectOf(d, value, getter, setter)};
        return rtProxyDefineOwnProperty(self.get(), key.get(), desc.get(), throwOnRefusal);
    }
    if (kind == HeapKind::Function) {
        bool answered = false;
        const bool ok = applyFunctionDescriptor(self, name, d, value, throwOnRefusal, answered);
        if (answered) return ok;
        rtPrepareFunctionOwnWrite(self);
        // The header's `name` or `length` becomes an ordinary property, which
        // the descriptor then changes. (Of a sealed function it stays: nothing
        // about it can change.)
        const std::string key = name.isString() ? rtUtf8Chars(name.string()) : std::string();
        if (self.get().asObject<FunctionHeader>()->ownsHeaderKey(key) &&
            rtIntegrityLevel(self.get()) == IntegrityLevel::Open) {
            const FunctionHeader* fn = self.get().asObject<FunctionHeader>();
            Rooted<Value> held{key == "name" ? rtKeyAsValue(fn->name) : Value::fromDouble(fn->length)};
            Rooted<Value> keyRoot{name.toValue()};
            PropertyInfo own;
            if (!fn->shape || !fn->shape->lookupProperty(name, own)) {
                if (rtIsExtensible(self.get())) {
                    self.get().asObject<ObjectHeader>()->setProp(
                        rtHeap(), rtArena(), keyRoot, held, /*ic=*/nullptr, /*enumerable=*/false,
                        /*defineOwn=*/true, /*receiver=*/nullptr, /*refusal=*/nullptr, /*writable=*/false,
                        /*configurable=*/true);
                } else {
                    // Its own already, so nothing is added to it but the entry.
                    uint32_t slot = 0;
                    ObjectHeader* live = ObjectHeader::dictDefine(
                        rtHeap(), rtArena(), self, PropertyKey::fromValue(keyRoot.get()),
                        /*enumerable=*/false, /*accessor=*/false, slot);
                    live->setSlot(slot, held.get());
                    entryOf(self.get(), PropertyKey::fromValue(keyRoot.get()))->writable = false;
                }
            }
            name = PropertyKey::fromValue(keyRoot.get());
        }
    }
    return applyDecodedDescriptor(self, name, d, value, getter, setter, throwOnRefusal);
}

// 7.3.7 CreateDataPropertyOrThrow: the complete descriptor
// { value, writable, enumerable, configurable: true } through the receiver's
// own [[DefineOwnProperty]], a refusal raised or answered.
// `ic` is the site's own entry, or null.
bool rtDefineDataPropertyComplete(Rooted<Value>& self, PropertyKey name, Rooted<Value>& value,
                                  bool throwOnRefusal, InlineCache* ic) {
    if (Value data; self.get().asObject<HeapObjectHeader>()->flags == HeapKind::Plain &&
                    !rtStringWrapperData(self.get(), data)) {
        return defineOrdinary(self, name, kValueAndEveryAttribute, value, nullptr, nullptr, throwOnRefusal, ic);
    }
    Rooted<Value> noGetter{Value::fromUndefined()};
    Rooted<Value> noSetter{Value::fromUndefined()};
    return applyToReceiver(self, name, kValueAndEveryAttribute, value, noGetter, noSetter, throwOnRefusal);
}

// ECMA-262 6.2.6.5 ToPropertyDescriptor followed by 10.1.6.3, which is what
// `Object.defineProperty` and `Reflect.defineProperty` are each a thin wrapper
// over. The errors of the DECODE — a non-object target, a descriptor that is
// not an object, a `get` that is not callable — are raised for both, and only
// the REFUSAL is the boolean `throwOnRefusal` chooses the meaning of.
bool rtObjectDefineOwnProperty(uint32_t argc, const uint64_t* argv, bool throwOnRefusal) {
    RootedArgs args(argc, argv);
    if (!rtObjectRequirePropertyTable(args[0], "defineProperty")) {
        return false;
    }
    Rooted<Value> self{args[0]};
    Rooted<Value> desc{args[2]};
    // The key first, and rooted: a store makes whatever copy its storage keeps.
    Rooted<Value> keyRoot{rtPropertyKeyValue(args[1])};

    DecodedDescriptor d;
    Rooted<Value> value{Value::fromUndefined()};
    Rooted<Value> getter{Value::fromUndefined()};
    Rooted<Value> setter{Value::fromUndefined()};
    if (!decodeDescriptor(desc, d, value, getter, setter)) return false;

    PropertyKey name = PropertyKey::fromValue(keyRoot.get());
    return applyToReceiver(self, name, d, value, getter, setter, throwOnRefusal);
}

// 20.1.2.4 Object.defineProperty: DefinePropertyOrThrow, so a refusal is the
// TypeError, and the answer is the target itself.
uint64_t rtObjectDefineProperty(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{args[0]};
    if (!rtObjectDefineOwnProperty(argc, argv, /*throwOnRefusal=*/true)) {
        return Value::fromUndefined().rawBits();
    }
    return self.get().rawBits();
}

// 20.1.2.3 Object.defineProperties, and the loop `Object.create`'s second
// argument shares with it.
bool rtObjectDefineFromDescriptors(Rooted<Value>& target, Rooted<Value>& descriptors) {
    // ToObject: the wrapper of a number, a boolean or a symbol has no own
    // property to define.
    const Value given = descriptors.get();
    if (!given.isObject() && !given.isString() && !given.isUndefined() && !given.isNull()) return true;
    if (given.isString() && given.asString<StringHeader>()->getLength() == 0) return true;
    if (!given.isObject()) {
        rtThrowTypeError("Property descriptors must be an object");
        return false;
    }
    // Step 3 is OwnPropertyKeys, the enumerable ones: the string keys
    // (Object.keys' answer) and then the enumerable symbol keys, in that
    // order (6.1.7.1). A symbol-keyed descriptor (a class's `[Symbol.x]`
    // method put on by hand) is defined like any other.
    Rooted<Value> keys{Value(bronze_object_keys(descriptors.get().rawBits()))};
    const uint32_t stringCount = keys.get().asObject<ArrayHeader>()->length;
    const uint64_t descriptorsBits = descriptors.get().rawBits();
    Rooted<Value> symbols{Value(rtObjectGetOwnPropertySymbols(0, 0, 1, &descriptorsBits))};
    std::vector<uint32_t> enumerableSymbols;
    if (symbols.get().isObject()) {
        const uint32_t n = symbols.get().asObject<ArrayHeader>()->length;
        for (uint32_t j = 0; j < n; ++j) {
            bool enumerable = false;
            if (rtOwnPropertyOf(descriptors, symbols.get().asObject<ArrayHeader>()->getElem(j), enumerable) &&
                enumerable) {
                enumerableSymbols.push_back(j);
            }
        }
    }
    const uint32_t count = stringCount + static_cast<uint32_t>(enumerableSymbols.size());
    auto keyAt = [&](uint32_t i) -> Value {
        return i < stringCount ? keys.get().asObject<ArrayHeader>()->getElem(i)
                               : symbols.get().asObject<ArrayHeader>()->getElem(enumerableSymbols[i - stringCount]);
    };

    // 20.1.2.3.1 is TWO loops, and the split is observable: step 4 decodes
    // every descriptor (each field may be a getter, and any of them may
    // throw), step 5 defines them, and both are `?` — so the first abrupt
    // completion of the decode ends the operation before ANYTHING has been
    // defined. A batch either lands whole or not at all with respect to its
    // own decoding. The three payloads of each descriptor are parked in one
    // rooted block, because the remaining descriptors' getters run and
    // allocate between a decode and its apply.
    std::vector<DecodedDescriptor> decoded(count);
    // The keys stay in `keys`, which is rooted; the apply loop reads each
    // back from there, since a vector of them would be no root.
    RootedBlock payloads(count * 3);
    for (uint32_t i = 0; i < count; ++i) {
        Rooted<Value> key{keyAt(i)};
        Rooted<Value> desc{
            Value(bronze_elem_get(descriptors.get().rawBits(), key.get().rawBits()))};
        Rooted<Value> value{Value::fromUndefined()};
        Rooted<Value> getter{Value::fromUndefined()};
        Rooted<Value> setter{Value::fromUndefined()};
        if (!decodeDescriptor(desc, decoded[i], value, getter, setter)) return false;
        payloads.set(i * 3, value.get());
        payloads.set(i * 3 + 1, getter.get());
        payloads.set(i * 3 + 2, setter.get());
    }
    for (uint32_t i = 0; i < count; ++i) {
        // Re-read from the block each turn: the collector keeps those slots
        // current across whatever the apply before this one allocated.
        Rooted<Value> value{Value(payloads.data()[i * 3])};
        Rooted<Value> getter{Value(payloads.data()[i * 3 + 1])};
        Rooted<Value> setter{Value(payloads.data()[i * 3 + 2])};
        Rooted<Value> key{rtPropertyKeyValue(keyAt(i))};
        // DefinePropertyOrThrow: 20.1.2.3.1 step 5.b.
        if (!applyToReceiver(target, PropertyKey::fromValue(key.get()), decoded[i], value, getter,
                             setter,
                             /*throwOnRefusal=*/true)) {
            return false;
        }
    }
    return true;
}

uint64_t rtObjectDefineProperties(uint64_t, uint64_t, uint32_t argc, const uint64_t* argv) {
    RootedArgs args(argc, argv);
    if (!rtObjectRequirePropertyTable(args[0], "defineProperties")) {
        return Value::fromUndefined().rawBits();
    }
    Rooted<Value> target{args[0]};
    Rooted<Value> descriptors{args[1]};
    rtObjectDefineFromDescriptors(target, descriptors);
    return target.get().rawBits();
}

extern "C" {

// One key of an `Object.defineProperties(o, { k: { ... }, ... })` whose
// descriptors were all object literals, so 6.2.6.5's answer was a compile-time
// fact and `mask` is that fact (BRONZE_ABI_DESC_*).
//
// What it saves is the descriptor OBJECTS: three.js gives every `Object3D` six
// of them, each allocated, each then read back one field name at a time. What
// it must not change is anything else, so the target is checked with the same
// predicate and the same member name the generic member uses, and the define
// itself is 10.1.6.3 through the same `applyDecodedDescriptor` the decode
// hands its result to.
void bronze_define_own_attr(uint64_t objBits, uint32_t keyIndex, uint64_t valBits,
                            uint32_t mask) {
    Value objVal(objBits);
    // 20.1.2.3 step 1 (20.1.2.4's for the single-key spelling). The lowering
    // emits a run of these for one call, and the first of them stands where
    // the member's own check stood, so a target that is not an object throws
    // before any key of the literal is defined.
    const char* member =
        (mask & BRONZE_ABI_DESC_FROM_DEFINE_PROPERTY) != 0 ? "defineProperty" : "defineProperties";
    if (!rtObjectRequirePropertyTable(objVal, member)) return;

    StringHeader* keyHeader = rtKeyHeader(keyIndex);
    if (!keyHeader) fatal("property definition with an unregistered key index");

    Rooted<Value> self{objVal};
    Rooted<Value> value{Value(valBits)};

    // An inherited descriptor field is a real program, and the only way to keep
    // it observable is to let the generic member see it: the fields the literal
    // wrote go into a real descriptor object, whose prototype is the polluted
    // one, and 6.2.6.5 reads it as it would have.
    if (!literalDescriptorFieldsAreOwnOnly()) {
        Rooted<Value> key{Value::fromString(keyHeader)};
        Rooted<Value> desc{Value(bronze_create_object())};
        if (mask & BRONZE_ABI_DESC_HAS_VALUE) putField(desc, "value", value);
        Rooted<Value> flag{Value::fromUndefined()};
        if (mask & BRONZE_ABI_DESC_HAS_WRITABLE) {
            flag.set(Value::fromBool((mask & BRONZE_ABI_DESC_WRITABLE) != 0));
            putField(desc, "writable", flag);
        }
        if (mask & BRONZE_ABI_DESC_HAS_ENUMERABLE) {
            flag.set(Value::fromBool((mask & BRONZE_ABI_DESC_ENUMERABLE) != 0));
            putField(desc, "enumerable", flag);
        }
        if (mask & BRONZE_ABI_DESC_HAS_CONFIGURABLE) {
            flag.set(Value::fromBool((mask & BRONZE_ABI_DESC_CONFIGURABLE) != 0));
            putField(desc, "configurable", flag);
        }
        const uint64_t call[3] = {self.get().rawBits(), key.get().rawBits(),
                                  desc.get().rawBits()};
        rtObjectDefineProperty(0, 0, 3, call);
        return;
    }

    DecodedDescriptor d;
    d.hasValue = (mask & BRONZE_ABI_DESC_HAS_VALUE) != 0;
    d.hasWritable = (mask & BRONZE_ABI_DESC_HAS_WRITABLE) != 0;
    d.hasEnumerable = (mask & BRONZE_ABI_DESC_HAS_ENUMERABLE) != 0;
    d.hasConfigurable = (mask & BRONZE_ABI_DESC_HAS_CONFIGURABLE) != 0;
    d.wantWritable = (mask & BRONZE_ABI_DESC_WRITABLE) != 0;
    d.wantEnumerable = (mask & BRONZE_ABI_DESC_ENUMERABLE) != 0;
    d.wantConfigurable = (mask & BRONZE_ABI_DESC_CONFIGURABLE) != 0;

    // No accessor half can reach here: the mask has no bits for `get` or `set`,
    // and the lowering refuses a descriptor literal that names either.
    Rooted<Value> noGetter{Value::fromUndefined()};
    Rooted<Value> noSetter{Value::fromUndefined()};
    const PropertyKey key = PropertyKey::forString(keyHeader);
    // 20.1.2.3.1 step 5 is DefinePropertyOrThrow, so a refusal is 20.1.2.4's
    // TypeError and the keys already defined stay defined.
    applyToReceiver(self, key, d, value, noGetter, noSetter, /*throwOnRefusal=*/true);
}

}  // extern "C"

}  // namespace bronze::runtime
