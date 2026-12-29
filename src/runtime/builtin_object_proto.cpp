// `Object.prototype` (ECMA-262 20.1.3) — the intrinsic every plain object
// inherits from, and the six members bronze answers on it.
//
// It is a real object on the real chain, found by the ordinary prototype walk —
// not a table consulted beside it, which is what every other builtin receiver
// in bronze still is. The difference is the whole point: a method here can be
// held, compared, passed to `.call`, and replaced, and `Object.getPrototypeOf({})`
// has something true to answer.
//
// Its own translation unit, and the seam is the receiver. Every function in
// builtin_object.cpp takes its subject as an ARGUMENT — `Object.keys(o)` is a
// static that could have been a free function — while every function here takes
// it as `this`, off a chain a program can reach and modify. That is why the two
// disagree about what a bad receiver means: a static raises the TypeError its
// clause names, and a method here can only have been reached THROUGH a
// receiver, so a kind bronze cannot walk is a refusal rather than a throw.
//
// The two files still build one pair of intrinsics, because 20.1.2.1 and
// 20.1.3.1 make the namespace and the prototype each other's property — so
// `ensureObjectIntrinsics` stays in builtin_object.cpp and reaches the table
// below through `rtInstallObjectProtoMethods`, exactly as `String.prototype`'s
// members reach the object builtin_wrappers.cpp allocates.
//
// Every member is defined NON-ENUMERABLE, per 20.1.3. That is not tidiness:
// `for-in` walks the prototype chain, so an enumerable member here would appear
// in every for-in over every object in the program. `Object.keys`, spread and
// `JSON.stringify` ask for own enumerable keys and so cannot see it either,
// which is why this object could be introduced under a suite of pinned
// expectations without moving one of them.

#include <iterator>
#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/integrity.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/object.h"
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

namespace {

// Steps 1 and 2 of every member here except `toString`: `null` and `undefined`
// have no ToObject, and the TypeError that says so is the one thing these
// clauses agree on before they diverge.
bool requireNonNullish(Value self, const char* method) {
    if (!self.isNull() && !self.isUndefined()) return true;
    rtThrowTypeError(std::string("Object.prototype.") + method + " called on null or undefined");
    return false;
}

// ---- Own properties, kind by kind ------------------------------------------
//
// `hasOwnProperty` (20.1.3.2) and `propertyIsEnumerable` (20.1.3.4) are one
// question asked twice — does the RECEIVER ITSELF define this key, and is that
// definition enumerable — so they are one function here. Written twice they
// would come to disagree about a kind, and then `propertyIsEnumerable`
// answering false where `hasOwnProperty` answered true would mean "own and
// non-enumerable" on some receivers and "this one has no arm" on others.
//
// It is NOT `in`'s dispatch (rt_operator.cpp) with the chain walk removed, and
// the difference is the point: `in` asks own-OR-INHERITED and answers a
// shapeless receiver out of its member table, because that table stands in for
// the prototype object bronze has not built. Every entry in such a table is
// therefore an INHERITED member, and none of them may be visible from here.
// `'push' in arr` is true and `arr.hasOwnProperty('push')` is false, and that
// is not a divergence between two copies of one answer — it is the two
// questions giving their own.
//
// A receiver whose own keys bronze genuinely cannot enumerate is refused by
// name rather than reported absent. There is exactly one: a String exotic
// OBJECT, whose 10.4.3.4 index properties are synthesised on the property path
// and live in no shape (rt_object.cpp carries the reasoning).
static_assert(HeapKind::Count == 21,
              "a HeapKind was added or removed: give the own-property switch below an arm for "
              "it. `hasOwnProperty` and `propertyIsEnumerable` are reachable from EVERY "
              "receiver now that the chain runs past the member tables, so a kind with no arm "
              "is a receiver those two cannot answer about.");

// What a shape slot holds, as a descriptor. Two arms below read the same
// storage -- a plain object's own shape and a function's statics object -- so
// the translation lives once, and reads the slots WITHOUT allocating: the
// caller roots them before it allocates anything.
void fillFromShape(ObjectHeader* obj, const PropertyInfo& info, OwnPropertyDetail& out) {
    out.accessor = info.accessor;
    out.writable = info.writable;
    out.enumerable = info.enumerable;
    out.configurable = info.configurable;
    if (info.accessor) {
        out.getter = obj->getSlot(info.slot);
        out.setter = obj->getSlot(info.slot + 1);
    } else {
        out.value = obj->getSlot(info.slot);
        out.valueKnown = true;
    }
}

bool ownProperty(Rooted<Value>& self, Value keyVal, OwnPropertyDetail& out) {
    out = OwnPropertyDetail{};
    // ToPropertyKey (7.1.19) FIRST: it runs ToString, which allocates, so no
    // header below may be read across it. The key is rooted, and `name` (a
    // local, which pins what it names, gc_contract.md 2.5) stays current
    // across the allocations further down.
    Rooted<Value> keyRoot{rtPropertyKeyValue(keyVal)};
    PropertyKey name = PropertyKey::fromValue(keyRoot.get());
    const std::string key = name.isString() ? rtAsciiChars(name.string()) : std::string();
    uint32_t index = 0;

    if (!self.get().isObject()) {
        // Step 2 is ToObject(this). bronze builds no box for a number, a
        // boolean or a symbol — and needs none: 21.1, 20.3 and 20.4 give those
        // wrappers no own property, so the answer is false whatever the key was.
        // A STRING is the one primitive whose box has own properties, and
        // 10.4.3.4 and 10.4.3.5 make them exactly its `length` and its indices.
        if (!self.get().isString() || !name.isString()) return false;
        // 10.4.3.4 and 10.4.3.5 fix both: `length` and every index are
        // non-writable and non-configurable, and only an index is enumerable.
        out.writable = false;
        out.configurable = false;
        if (key == "length") {
            out.value = Value::fromDouble(self.get().asString<StringHeader>()->getLength());
            out.valueKnown = true;
            return true;
        }
        if (!rtIsIntegerLikeKey(key, index)) return false;
        if (index >= self.get().asString<StringHeader>()->getLength()) return false;
        out.enumerable = true;
        return true;
    }

    switch (self.get().asObject<HeapObjectHeader>()->flags) {
        case HeapKind::Plain: {
            if (Value data; rtStringWrapperData(self.get(), data)) {
                if (name.isString()) {
                    if (key == "length") {
                        out.writable = false;
                        out.configurable = false;
                        out.value = Value::fromDouble(data.asString<StringHeader>()->getLength());
                        out.valueKnown = true;
                        return true;
                    }
                    if (rtIsIntegerLikeKey(key, index) &&
                        index < data.asString<StringHeader>()->getLength()) {
                        out.writable = false;
                        out.configurable = false;
                        out.enumerable = true;
                        return true;
                    }
                }
            }
            auto* obj = self.get().asObject<ObjectHeader>();
            PropertyInfo info;
            if (!obj->shape || !obj->shape->lookupProperty(name, info)) return false;
            fillFromShape(obj, info, out);
            return true;
        }
        case HeapKind::Function: {
            // Three storage places, and 10.2 gives each its attributes.
            // `prototype` (10.2.11) and the `length`/`name` pair (10.2.10,
            // 10.2.9) are all non-enumerable and live outside the statics
            // object; a static or an assigned property carries whatever
            // attribute the shape recorded for it.
            //
            // `prototype` is there for every function whose syntax gave it
            // one (10.2.4) and for no other — an arrow, a method, an async
            // function and %Function.prototype% have none — which is the
            // answer `in` gives too.
            if (key == "prototype") {
                if (!self.get().asObject<FunctionHeader>()->hasPrototypeProperty()) return false;
                // 10.2.4: non-enumerable and non-configurable, and writable
                // until `Object.freeze` takes that away. The VALUE is not
                // reported: bronze materialises the slot on demand, and doing
                // so allocates.
                out.configurable = false;
                out.writable = rtFunctionPrototypeWritable(self.get());
                return true;
            }
            if (self.get().asObject<FunctionHeader>()->ownsHeaderKey(key) &&
                !(keyVal.isString() && rtFunctionShapeHolds(self.get(), keyVal))) {
                // 10.2.9 and 10.2.10: { writable: false, enumerable: false,
                // configurable: true }. `length` is a number already in the
                // header; `name` would have to be copied out of the arena into
                // a heap string, which allocates.
                out.writable = false;
                if (key == "length") {
                    out.value =
                        Value::fromDouble(self.get().asObject<FunctionHeader>()->length);
                    out.valueKnown = true;
                }
                return true;
            }
            // The function's OWN shape and not its chain: `extends` roots it
            // at the base class, and a static a derived class INHERITS is not
            // an own property of the derived constructor.
            PropertyInfo info;
            auto* holder = self.get().asObject<ObjectHeader>();
            if (!holder->shape || !holder->shape->lookupProperty(name, info)) return false;
            fillFromShape(holder, info, out);
            return true;
        }
        case HeapKind::Array: {
            // ArrayCreate's `length` (10.4.2.2) is own, writable and
            // non-enumerable; an element is own and enumerable, because
            // CreateDataProperty defines it so. A HOLE is a key that is not
            // there at all, which is the whole difference `delete a[1]` makes.
            if (key == "length") {
                out.configurable = false;
                out.writable = rtArrayLengthWritable(self.get());
                out.value = Value::fromDouble(self.get().asObject<ArrayHeader>()->length);
                out.valueKnown = true;
                return true;
            }
            if (name.isString() && rtIsIntegerLikeKey(key, index)) {
                if (!self.get().asObject<ArrayHeader>()->hasElem(index)) {
                    // An exotic element is the named property it is stored as.
                    PropertyInfo exotic;
                    if (!rtArrayExoticEntry(self.get(), index, exotic)) return false;
                    fillFromShape(self.get().asObject<ArrayHeader>()->object(), exotic, out);
                    return true;
                }
                out.enumerable = true;
                // `Object.freeze` and `Object.seal` are the only things that
                // take either attribute away, and integrity.h answers both --
                // the same two questions an element write and an element delete
                // already ask, so a frozen array cannot report one answer here
                // and another there.
                out.writable =
                    rtArrayElementWriteRefusal(self.get(), index) == SetRefusal::None;
                out.configurable = rtArrayElementsConfigurable(self.get());
                out.value = self.get().asObject<ArrayHeader>()->getElem(index);
                out.valueKnown = true;
                return true;
            }
            // A NAMED property: one a program assigned, a match array's
            // `index`/`input`/`groups` (22.2.7.2), or an `arguments` object's
            // `callee`. Asked of rt_prop_array.cpp, which is where every path
            // that has an opinion about an array's own properties asks.
            PropertyInfo info;
            if (!rtArrayOwnNamed(self.get(), name, info)) return false;
            fillFromShape(self.get().asObject<ArrayHeader>()->object(), info, out);
            return true;
        }
        case HeapKind::TypedArray: {
            // 10.4.5.1: a NUMERIC key is an element within the length or
            // nothing — `length`, `buffer`, `byteLength`, `byteOffset` and
            // `BYTES_PER_ELEMENT` all read like own properties on the property
            // path and are not: 23.2.3 makes the first four accessors on
            // `%TypedArray%.prototype` and 23.2.6.2 puts `BYTES_PER_ELEMENT`
            // on the constructor's prototype. Any other key is the ordinary
            // question of the shape the view carries (a subclass field, an
            // expando).
            if (name.isString() && rtIsIntegerLikeKey(key, index)) {
                if (index >= self.get().asObject<TypedArrayHeader>()->length) return false;
                // 10.4.5.1 gives an integer-indexed property all three
                // attributes, which is the struct's default; the value is not
                // reported because a BigInt element's would allocate.
                out.enumerable = true;
                return true;
            }
            if (name.isString() && rtIsCanonicalNumericString(key)) return false;
            [[fallthrough]];
        }
        case HeapKind::RegExp:
            // 22.2.3.2 RegExpAlloc defines exactly one own property, held in
            // the header: `lastIndex` { writable: true, enumerable: false,
            // configurable: false }, its writability being the one thing
            // `Object.freeze` takes away. Everything else 22.2.6 gives a
            // RegExp — `source`, `flags`, `global` and the rest — is an
            // accessor on the prototype; an expando is the shape's below.
            if (self.get().asObject<HeapObjectHeader>()->flags == HeapKind::RegExp &&
                key == "lastIndex") {
                out.configurable = false;
                out.writable = rtIntegrityLevel(self.get()) != IntegrityLevel::Frozen;
                out.value = rtRegExpLastIndexValue(self.get());
                out.valueKnown = true;
                return true;
            }
            [[fallthrough]];
        case HeapKind::ArrayBuffer:
        case HeapKind::DataView: {
            // 25.1.6 and 25.3.4 put every member on a prototype — `byteLength`
            // included, which is an accessor — so what the shape holds is only
            // what a program put there.
            auto* obj = self.get().asObject<ObjectHeader>();
            PropertyInfo info;
            if (!obj->shape || !obj->shape->lookupProperty(name, info)) return false;
            fillFromShape(obj, info, out);
            return true;
        }
        case HeapKind::ModuleNamespace: {
            // 10.4.6.1: an export is own, writable and ENUMERABLE, and
            // `@@toStringTag` is the one own key that is not an export.
            if (name.isSymbol()) {
                Value tag;
                if (!rtModuleNamespaceOwnSymbol(self.get(), name.toValue(), tag)) return false;
                // All three false, per the clause; the tag is a static string,
                // so reporting it costs nothing.
                out.writable = false;
                out.configurable = false;
                out.value = tag;
                out.valueKnown = true;
                return true;
            }
            if (!rtModuleNamespaceHasExport(self.get(), name.string())) return false;
            // 10.4.6.5 step 4 reads the binding, which throws while it is
            // uninitialized.
            rtModuleNamespaceGet(self.get(), name.string(), out.value);
            out.valueKnown = true;
            out.enumerable = true;
            // 10.4.6.5: writable (the EXPORTING module may still assign) and
            // NON-configurable, which is the half a proxy over a namespace can
            // see -- builtin_object_descriptor.cpp carries the reasoning.
            out.configurable = false;
            return true;
        }
        case HeapKind::Proxy:
            // 10.5.5 [[GetOwnProperty]]: the `getOwnPropertyDescriptor` trap,
            // or the target's answer. The forward path re-enters this switch
            // through `rtOwnPropertyOf`, because a target can be any kind it
            // already has an arm for.
            return rtProxyGetOwnProperty(self.get(), keyVal, out);
        case HeapKind::Iterator:
        case HeapKind::Env:
        case HeapKind::SlotBlock:
        case HeapKind::ValueBlock:
        case HeapKind::NumberBlock:
            // Not JS values: nothing hands a program one, so reaching this is a
            // lowering bug rather than something a program did. A slot block is
            // the strongest case of that — the only word naming one is a field
            // of the object whose properties it holds.
            fatal("internal: an own-property test on an environment, iteration, "
                  "slot-block or value-block record");
        default:
            fatal((std::string("internal: an own-property test on ") +
                   rtObjectKindName(self.get()) + ", a heap kind this switch has no arm for")
                      .c_str());
    }
}

// The common receiver of both members, answered without the general path's
// key interning and character copy: a PLAIN object that is no String wrapper,
// asked about a key that is already a property key (a string or a symbol, so
// 7.1.19 ToPropertyKey is the identity and runs no user code). Its own
// properties are exactly its shape's (the Plain arm of ownProperty above,
// minus the wrapper's synthesised ones), and a shape lookup compares keys by
// content, so an unintern'd string finds what its interned copy would.
// Nothing here allocates. Returns false when the receiver or key is not that
// case, leaving `found` unset.
static bool plainOwnLookup(uint64_t thisBits, uint32_t argc, const uint64_t* argv, bool& found,
                           PropertyInfo& info) {
    if (argc == 0) return false;
    const Value self(thisBits);
    const Value key(argv[0]);
    if (!self.isObject() || (!key.isString() && !key.isSymbol())) return false;
    auto* obj = self.asObject<ObjectHeader>();
    if (obj->header.flags != HeapKind::Plain || obj->shape == nullptr) return false;
    if (Value data; rtStringWrapperData(self, data)) return false;  // its characters: the general path
    const PropertyKey name = key.isString() ? PropertyKey::forString(key.asString<StringHeader>())
                                            : PropertyKey::fromValue(key);
    found = obj->shape->lookupProperty(name, info);
    return true;
}

uint64_t objectProtoHasOwnProperty(uint64_t, uint64_t thisBits, uint32_t argc,
                                   const uint64_t* argv) {
    bool hit = false;
    PropertyInfo hitInfo;
    if (plainOwnLookup(thisBits, argc, argv, hit, hitInfo)) return Value::fromBool(hit).rawBits();
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    // 20.1.3.2: the key's conversion, which can run code, is the first step.
    Rooted<Value> key{args[0]};
    key.set(rtToPropertyKey(key));
    if (!requireNonNullish(self.get(), "hasOwnProperty")) {
        return Value::fromUndefined().rawBits();
    }
    OwnPropertyDetail found;
    return Value::fromBool(ownProperty(self, key.get(), found)).rawBits();
}

// 20.1.3.4. Own AND enumerable — a name that is only inherited answers false
// here where `in` answers true, and a class method (15.7.14 defines it
// non-enumerable) answers false where `hasOwnProperty` answers true.
uint64_t objectProtoPropertyIsEnumerable(uint64_t, uint64_t thisBits, uint32_t argc,
                                         const uint64_t* argv) {
    bool hit = false;
    PropertyInfo hitInfo;
    if (plainOwnLookup(thisBits, argc, argv, hit, hitInfo)) {
        return Value::fromBool(hit && hitInfo.enumerable).rawBits();
    }
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!requireNonNullish(self.get(), "propertyIsEnumerable")) {
        return Value::fromUndefined().rawBits();
    }
    OwnPropertyDetail found;
    const bool own = ownProperty(self, args[0], found);
    return Value::fromBool(own && found.enumerable).rawBits();
}

// 20.1.3.3. Walks the ARGUMENT's chain looking for the receiver, so it answers
// about ancestry rather than about identity: an object is not its own
// prototype, and the walk starts one link up for that reason.
//
// The receiver may be ANY value — it is compared by identity and never read.
// A PRIMITIVE one is false by construction: step 2's ToObject would make a
// fresh box, and a box nothing else has ever seen is in no chain.
//
// The walk over the argument is where bronze's missing intrinsics would show,
// and they do not stop it. Above a shapeless object the chain is
// `<Kind>.prototype` and then `Object.prototype`, and bronze never hands the
// first of those to a program — so it cannot be the receiver, and the whole
// remaining question is whether the receiver is `Object.prototype`. That is how
// `Object.prototype.isPrototypeOf([])` reaches its `true` without an
// `Array.prototype` existing to walk through, where before this it answered a
// silent `false`. A module namespace is the one object with no chain at all
// (10.4.6.1 fixes [[Prototype]] at null).
uint64_t objectProtoIsPrototypeOf(uint64_t, uint64_t thisBits, uint32_t argc,
                                  const uint64_t* argv) {
    RootedArgs args(argc, argv);
    Rooted<Value> self{Value(thisBits)};
    if (!args[0].isObject()) return Value::fromBool(false).rawBits();
    if (!requireNonNullish(self.get(), "isPrototypeOf")) {
        return Value::fromUndefined().rawBits();
    }
    if (!self.get().isObject()) return Value::fromBool(false).rawBits();
    // Before any raw pointer is taken: the first call builds the intrinsic.
    const uint64_t objectProto = rtObjectPrototype().rawBits();
    const uint64_t target = self.get().rawBits();

    Rooted<Value> walker{args[0]};
    for (uint32_t depth = 0; depth < ObjectHeader::kMaxPrototypeDepth; ++depth) {
        const uint16_t kind = walker.get().asObject<HeapObjectHeader>()->flags;
        if (kind == HeapKind::ModuleNamespace) return Value::fromBool(false).rawBits();
        Value nextVal = Value::fromUndefined();
        if (kind == HeapKind::Proxy) {
            // Step 3.a is `V.[[GetPrototypeOf]]()`: a proxy link answers with
            // its `getPrototypeOf` trap (10.5.1), and the walk goes on from
            // whatever it said.
            nextVal = rtProxyGetPrototypeOf(walker.get());
            if (!nextVal.isObject()) return Value::fromBool(false).rawBits();
        } else if (!HeapKind::shapeNamesPrototype(kind)) {
            // A function, an array or an exotic subclass instance names its
            // [[Prototype]] beside the value rather than in a shape, and it
            // may be an object a program holds — a class's parent, a kind's
            // prototype, `Function.prototype` — so the walk goes through it.
            // Only a link with no object to hand back is the one-question case:
            // `<Kind>.prototype` then `Object.prototype`, neither reachable.
            if (!rtShapelessPrototypeOf(walker.get(), nextVal)) {
                return Value::fromBool(target == objectProto).rawBits();
            }
            if (!nextVal.isObject()) return Value::fromBool(false).rawBits();
        } else {
            Shape* shape = walker.get().asObject<ObjectHeader>()->shape;
            nextVal = shape ? shape->prototypeValue() : Value::fromUndefined();
            if (!nextVal.isObject()) return Value::fromBool(false).rawBits();
        }
        if (nextVal.rawBits() == target) return Value::fromBool(true).rawBits();
        walker.set(nextVal);
    }
    rtThrowTypeError("prototype chain too deep (a cycle?)");
}

// 20.1.3.7 ToObject(this), which for an object is the object — whatever kind it
// is, since an identity function needs nothing from its receiver.
//
// Answering with the receiver is what makes `'' + {}` "[object Object]" rather
// than a TypeError: 7.1.1.1 calls this first under hint default, gets something
// that is not a primitive, and carries on to `toString`. A `valueOf` that
// answered a primitive here would stop that search, which is exactly what a
// program's own override is for.
//
// A PRIMITIVE is where ToObject has work to do: the answer is its box, a fresh
// one, which is what makes `Object.prototype.valueOf.call(x) === x` false for
// every primitive but `undefined` and `null` (those two are the TypeError).
// Reachable only through `.call`: every primitive that has a prototype of its
// own answers `valueOf` from it first.
uint64_t objectProtoValueOf(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (!requireNonNullish(self, "valueOf")) return Value::fromUndefined().rawBits();
    if (self.isObject()) return self.rawBits();
    return rtToObject(self).rawBits();
}

// 20.1.3.6 steps 4 through 14: the BUILTIN TAG, chosen from what the receiver
// is rather than from anything it carries.
//
// It is a fixed list and an ordered one. `Array` comes before `Arguments` and
// `Arguments` before `Function` because an arguments object is an array in
// bronze (10.2.11 is stood in for by an ordinary array with a `callee`
// accessor) and the specification's steps are tried in that order too — step 4
// asks IsArray, step 5 asks for [[ParameterMap]]. Reversing them would tag
// every arguments object "Array".
//
// The clause's remaining entries are internal slots, and bronze answers each
// from the nearest thing it has to one:
//
//   - [[ErrorData]] is `rtIsErrorInstance`, a walk to `Error.prototype`. bronze
//     builds every error from one of five constructors whose prototypes all
//     chain to it, so the walk is the brand.
//   - [[BooleanData]], [[StringData]] and [[NumberData]] are the wrappers'
//     internal slots, read through the same accessors `valueOf` uses.
//   - [[DateValue]] is the Date's branded slot (builtin_date.cpp).
const char* builtinTag(Value self) {
    if (self.isNumber()) return "Number";   // step 9, via the box that is not built
    if (self.isString()) return "String";   // step 10
    if (self.isBool()) return "Boolean";    // step 8
    // A symbol reaches none of steps 4-14, so its tag is step 14's "Object" and
    // the real answer comes from step 15: `Symbol.prototype[@@toStringTag]` is
    // the string "Symbol" (20.4.3.6), found by the ordinary walk.
    if (!self.isObject()) return "Object";
    switch (self.asObject<HeapObjectHeader>()->flags) {
        case HeapKind::Array:
            return rtIsArgumentsObject(self) ? "Arguments" : "Array";
        case HeapKind::Function:
            return "Function";
        case HeapKind::RegExp:
            return "RegExp";
        case HeapKind::Proxy:
            // Steps 4 and 6 are the two tests that see through a proxy: 7.2.2
            // IsArray to its target, and IsCallable, which 10.5.14 fixed at
            // creation. Every other arm asks for a slot a proxy has not got.
            // A revoked proxy is IsArray's TypeError, thrown from here.
            if (rtIsArray(self)) return "Array";
            return rtIsCallableValue(self) ? "Function" : "Object";
        default:
            break;
    }
    if (rtIsErrorInstance(self)) return "Error";
    // Step 14's [[DateValue]] arm. A Date is an ordinary plain object with a
    // slot, so nothing about the flags word above could have told it apart.
    if (rtIsDateObject(self)) return "Date";
    if (Value data; rtStringWrapperData(self, data)) return "String";
    if (Value data; rtBooleanWrapperData(self, data)) return "Boolean";
    if (Value data; rtNumberWrapperData(self, data)) return "Number";
    // Everything else — a plain object, a Map, a Set, a typed array, a module
    // namespace — is step 14's "Object", and reads as something else only if
    // step 15's @@toStringTag says so.
    return "Object";
}

}  // namespace

// The own-property question, for the callers outside this file that must ask
// it exactly as `hasOwnProperty` does — a proxy's forwarded [[GetOwnProperty]]
// is the one, and two copies of "does this receiver have an own `k`" is
// precisely what the switch above exists to prevent.
bool rtOwnPropertyOf(Rooted<Value>& self, Value keyVal, OwnPropertyDetail& out) {
    return ownProperty(self, keyVal, out);
}

bool rtOwnPropertyOf(Rooted<Value>& self, Value keyVal, bool& enumerable) {
    OwnPropertyDetail found;
    const bool own = ownProperty(self, keyVal, found);
    enumerable = found.enumerable;
    return own;
}

// 20.1.3.6 Object.prototype.toString.
//
// Its receiver rule is the one thing here that is not the ordinary one: steps 1
// and 2 answer for `undefined` and `null` BEFORE step 3's ToObject, which is
// why those two have an answer at all where every other member of this file
// raises for them. So this does not go through `requireProtoReceiver`.
//
// Nor does it refuse a receiver bronze cannot walk. The other members of
// 20.1.3 need the receiver's own property table and refuse a kind that has
// none; this one needs a tag, and every kind has one — which is exactly why
// `Object.prototype.toString.call(x)` is the type probe real code uses it as,
// and why making it die on a Map would be worse than useless.
uint64_t rtObjectProtoToString(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Value self(thisBits);
    if (self.isUndefined()) return rtMakeString("[object Undefined]").rawBits();
    if (self.isNull()) return rtMakeString("[object Null]").rawBits();

    // Step 4 onward wants O = ToObject(this). bronze does not build the box:
    // every question below is about what the value IS, and a wrapper's answer
    // to each is the wrapped primitive's — `builtinTag` names the two places
    // that would have differed, and neither does.
    //
    // The receiver is rooted BEFORE the tag is computed, not after. Several of
    // the questions `builtinTag` asks — is this an arguments object, a Date, a
    // wrapper — go through property lookups that can allocate, and under a
    // moving collector an allocation relocates the receiver. Reading the tag
    // through an unrooted copy survived, because the tag is a static string;
    // carrying that copy forward into the property GET below did not, and the
    // read landed in a recycled block.
    Rooted<Value> receiver{self};
    std::string tag = builtinTag(receiver.get());

    // Steps 15-17. An ordinary property GET, so a user-installed
    // `[Symbol.toStringTag]` — own or inherited — is found by the ordinary
    // prototype walk and WINS over the tag above. A non-string one is ignored
    // rather than coerced: step 17 keeps the builtin tag unless step 16 found a
    // String, which is what makes `{ [Symbol.toStringTag]: 42 }` read
    // "[object Object]" and not "[object 42]".
    //
    // For a receiver with no shape the walk has nowhere to go, and the answer
    // comes from rt_prop_symbol.cpp's `toStringTagOf` — the switch over heap
    // kinds that stands in for the prototype objects bronze does not have.
    // The order is what makes that sound: this read runs first and
    // unconditionally, so anything a program installed is consulted before
    // any stand-in can be.
    Rooted<Value> key{Value::fromSymbol(rtSymbolToStringTag())};
    Rooted<Value> found{
        Value(bronze_elem_get(receiver.get().rawBits(), key.get().rawBits()))};
    if (found.get().isString()) tag = rtUtf8Chars(found.get().asString<StringHeader>());

    return rtMakeString("[object " + tag + "]").rawBits();
}

namespace {

// 20.1.3.5 Object.prototype.toLocaleString: `Invoke(O, "toString")` with no
// arguments, and nothing else. No locale is consulted — the name is a hook the
// subclasses of 21.1.3.4, 23.1.3.32 and friends override, and the base
// definition is a forwarding call — so this breaks no determinism rule.
//
// It reads `toString` off the RECEIVER rather than calling the function above,
// because that is the observable difference the clause exists for: an object
// with its own `toString` gets its own, and that is the whole point of
// `toLocaleString` being specified as an Invoke.
uint64_t objectProtoToLocaleString(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    Rooted<Value> key{rtMakeString("toString")};
    Rooted<Value> method{Value(bronze_elem_get(self.get().rawBits(), key.get().rawBits()))};
    if (!rtIsCallableValue(method.get())) {
        return rtThrowTypeError("Object.prototype.toLocaleString called on a receiver whose "
                                "`toString` is not a function")
            .rawBits();
    }
    return bronze_dynamic_call(method.get().rawBits(), self.get().rawBits(), 0, nullptr);
}

}  // namespace

// Annex B.2.2.1.1 get Object.prototype.__proto__
uint64_t objectProtoGetProto(uint64_t, uint64_t thisBits, uint32_t, const uint64_t*) {
    Rooted<Value> self{Value(thisBits)};
    if (self.get().isNull() || self.get().isUndefined()) {
        return rtThrowTypeError("Object.prototype.__proto__ called on null or undefined").rawBits();
    }
    const uint64_t argv[1] = {self.get().rawBits()};
    return objectGetPrototypeOf(0, 0, 1, argv);
}

// Annex B.2.2.1.2 set Object.prototype.__proto__
uint64_t objectProtoSetProto(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    Rooted<Value> self{Value(thisBits)};
    if (self.get().isNull() || self.get().isUndefined()) {
        return rtThrowTypeError("Object.prototype.__proto__ called on null or undefined").rawBits();
    }
    if (argc == 0) return BRONZE_ABI_UNDEFINED_BITS;
    Value protoVal(argv[0]);
    // B.2.2.1.2 steps 2 and 4: a non-object non-null VALUE and a primitive
    // RECEIVER are both quiet returns — the spec's own answer, not a skip.
    if (!protoVal.isObject() && !protoVal.isNull()) return BRONZE_ABI_UNDEFINED_BITS;
    if (!self.get().isObject()) return BRONZE_ABI_UNDEFINED_BITS;
    // An OBJECT receiver reaches step 5, [[SetPrototypeOf]], and for an array
    // or a function that is a real operation bronze has not built — the
    // prototype those kinds answer with is not a shape word a write here
    // could change. Refused by name rather than quietly returned, which
    // would leave the program believing the chain moved.
    // Step 5 is [[SetPrototypeOf]], and `Object.setPrototypeOf` is the same
    // operation — including its one non-storing success, a write of the
    // prototype the object already has. Delegating rather than restating is
    // what keeps `a.__proto__ = Array.prototype` and
    // `Object.setPrototypeOf(a, Array.prototype)` from disagreeing.
    const uint64_t args[2] = {self.get().rawBits(), protoVal.rawBits()};
    objectSetPrototypeOf(0, 0, 2, args);
    return BRONZE_ABI_UNDEFINED_BITS;
}

namespace {

// Annex B.2.2.2 / B.2.2.3, __defineGetter__(P, getter) / __defineSetter__(P,
// setter): ToObject(this), the function's callability, then
// DefinePropertyOrThrow(O, ToPropertyKey(P), { [[Get]] or [[Set]]: fn,
// enumerable, configurable }) — Object.defineProperty's own path, so a
// refusal (a non-configurable property, a non-extensible object, a proxy
// trap's false) is its TypeError and an index key trips what any accessor
// define trips.
uint64_t annexBDefineAccessor(uint64_t thisBits, uint32_t argc, const uint64_t* argv, const char* field,
                              const char* method) {
    Rooted<Value> self{Value(thisBits)};
    if (self.get().isNull() || self.get().isUndefined()) {
        return rtThrowTypeError(std::string("Object.prototype.") + method + " called on null or undefined")
            .rawBits();
    }
    Rooted<Value> obj{rtToObject(self.get())};
    Rooted<Value> key{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    Rooted<Value> fn{argc > 1 ? Value(argv[1]) : Value::fromUndefined()};
    if (!rtIsCallableValue(fn.get())) {
        return rtThrowTypeError(std::string("Object.prototype.") + method + ": Expecting function").rawBits();
    }
    Rooted<Value> desc{Value(bronze_create_object())};
    Rooted<Value> fieldKey{rtMakeString(field)};
    bronze_elem_set(desc.get().rawBits(), fieldKey.get().rawBits(), fn.get().rawBits(), /*strict=*/false);
    Rooted<Value> yes{Value::fromBool(true)};
    for (const char* flag : {"enumerable", "configurable"}) {
        Rooted<Value> flagKey{rtMakeString(flag)};
        bronze_elem_set(desc.get().rawBits(), flagKey.get().rawBits(), yes.get().rawBits(), /*strict=*/false);
    }
    key.set(rtToPropertyKey(key));
    const uint64_t args[3] = {obj.get().rawBits(), key.get().rawBits(), desc.get().rawBits()};
    rtObjectDefineProperty(0, 0, 3, args);
    return BRONZE_ABI_UNDEFINED_BITS;
}

uint64_t objectProtoDefineGetter(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return annexBDefineAccessor(thisBits, argc, argv, "get", "__defineGetter__");
}

uint64_t objectProtoDefineSetter(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return annexBDefineAccessor(thisBits, argc, argv, "set", "__defineSetter__");
}

// Annex B.2.2.4 / B.2.2.5, __lookupGetter__(P) / __lookupSetter__(P): the
// chain walked from ToObject(this) by [[GetOwnProperty]] and
// [[GetPrototypeOf]] (Object.getOwnPropertyDescriptor's and
// Object.getPrototypeOf's paths, so a proxy's traps run): the first own
// property found answers — its getter or setter if it is an accessor,
// `undefined` if it is data — and the end of the chain answers `undefined`.
uint64_t annexBLookupAccessor(uint64_t thisBits, uint32_t argc, const uint64_t* argv, const char* field,
                              const char* method) {
    Rooted<Value> self{Value(thisBits)};
    if (self.get().isNull() || self.get().isUndefined()) {
        return rtThrowTypeError(std::string("Object.prototype.") + method + " called on null or undefined")
            .rawBits();
    }
    Rooted<Value> holder{rtToObject(self.get())};
    Rooted<Value> key{argc > 0 ? Value(argv[0]) : Value::fromUndefined()};
    key.set(rtToPropertyKey(key));
    Rooted<Value> getKey{rtMakeString("get")};
    Rooted<Value> setKey{rtMakeString("set")};
    Rooted<Value> fieldKey{rtMakeString(field)};
    for (uint32_t depth = 0; depth <= ObjectHeader::kMaxPrototypeDepth; ++depth) {
        const uint64_t gopd[2] = {holder.get().rawBits(), key.get().rawBits()};
        Rooted<Value> desc{Value(rtObjectGetOwnPropertyDescriptor(0, 0, 2, gopd))};
        if (desc.get().isObject()) {
            bool enumerable = false;
            const bool accessor = rtOwnPropertyOf(desc, getKey.get(), enumerable) ||
                                  rtOwnPropertyOf(desc, setKey.get(), enumerable);
            if (!accessor) return BRONZE_ABI_UNDEFINED_BITS;
            return bronze_elem_get(desc.get().rawBits(), fieldKey.get().rawBits());
        }
        const uint64_t gpo[1] = {holder.get().rawBits()};
        holder.set(Value(objectGetPrototypeOf(0, 0, 1, gpo)));
        if (!holder.get().isObject()) return BRONZE_ABI_UNDEFINED_BITS;
    }
    return rtThrowRangeError("Maximum prototype chain depth exceeded").rawBits();
}

uint64_t objectProtoLookupGetter(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return annexBLookupAccessor(thisBits, argc, argv, "get", "__lookupGetter__");
}

uint64_t objectProtoLookupSetter(uint64_t, uint64_t thisBits, uint32_t argc, const uint64_t* argv) {
    return annexBLookupAccessor(thisBits, argc, argv, "set", "__lookupSetter__");
}

const NativeMethod kObjectProtoMethods[] = {
    {"__defineGetter__", objectProtoDefineGetter, 2, 2},
    {"__defineSetter__", objectProtoDefineSetter, 2, 2},
    {"__lookupGetter__", objectProtoLookupGetter, 1, 1},
    {"__lookupSetter__", objectProtoLookupSetter, 1, 1},
    {"hasOwnProperty", objectProtoHasOwnProperty, 1, 1},
    {"isPrototypeOf", objectProtoIsPrototypeOf, 1, 1},
    {"propertyIsEnumerable", objectProtoPropertyIsEnumerable, 1, 1},
    {"toLocaleString", objectProtoToLocaleString, 0, 0},
    {"toString", rtObjectProtoToString, 0, 0},
    {"valueOf", objectProtoValueOf, 0, 0},
};

// Every `@@species` getter the specification defines has this one body —
// `return this`, which is also %IteratorPrototype%[@@iterator]'s body
// (iterator.cpp). Interning is by code pointer, and MSVC's `/OPT:ICF` folds
// two identical bodies into ONE address, so without the profile record the
// getter and the iterator hook would be one function object with whichever
// name was interned first. The record is what keeps this a second pointer.
uint64_t speciesGetter(uint64_t, uint64_t self, uint32_t, const uint64_t*) {
    recordHelperCall("speciesGetter");
    return self;
}

}  // namespace

void rtDefineSpeciesGetter(Rooted<Value>& ctor) {
    rtEnsureFunctionProperties(ctor);
    Rooted<Value> key{Value::fromSymbol(rtSymbolSpecies())};
    Rooted<Value> getter{rtNativeFunction(speciesGetter, 0, "get [Symbol.species]", 0)};
    Rooted<Value> setter{Value::fromUndefined()};
    ObjectHeader::defineAccessor(rtHeap(), rtArena(), ctor, key, getter, setter,
                                 /*enumerable=*/false);
}

void rtDefineToStringTag(Rooted<Value>& obj, const char* tag) {
    Rooted<Value> key{Value::fromSymbol(rtSymbolToStringTag())};
    Rooted<Value> val{rtMakeString(tag)};
    obj.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, /*ic=*/nullptr,
                                                /*enumerable=*/false, /*defineOwn=*/true,
                                                /*receiver=*/nullptr, /*refused=*/nullptr,
                                                /*writable=*/false, /*configurable=*/true);
}

void rtInstallObjectProtoMethods(Rooted<Value>& proto) {
    // `rtDefineMethods` is a DefineOwnProperty with `enumerable: false`, which
    // is what 20.1.3 says every one of these is — and not an assignment, so a
    // member here cannot be swallowed by a setter anything installed first.
    rtDefineMethods(proto, kObjectProtoMethods, std::size(kObjectProtoMethods));
    {
        Rooted<Value> key{rtMakeString("__proto__")};
        // 10.2.9 step 5: an accessor's functions are named with the "get " /
        // "set " prefix, and 20.1.3.8.1 / .2 give them length 0 and 1.
        Rooted<Value> getter{rtNativeFunction(objectProtoGetProto, 0, "get __proto__", 0)};
        Rooted<Value> setter{rtNativeFunction(objectProtoSetProto, 1, "set __proto__", 1)};
        ObjectHeader::defineAccessor(rtHeap(), rtArena(), proto, key, getter, setter,
                                     /*enumerable=*/false);
    }
}

// Every 20.1.3 member is now built, `__proto__` and the four Annex B
// accessor methods included, so a full-chain miss really is an absent
// property. The function stays because the miss path calls it for every
// receiver kind, and the next unbuilt member belongs here rather than in a
// new mechanism.
void rtObjectProtoCheckMissingMember(const std::string&) {}

// The rest of the chain, for a receiver whose members bronze answers from a C
// table beside it rather than from a prototype object.
//
// Every object in the language inherits from this one, directly or through a
// prototype in between. A receiver with no shape cannot be walked, so before
// this step the search simply ENDED — and `hasOwnProperty`, `valueOf`,
// `isPrototypeOf` and `propertyIsEnumerable` read `undefined` on a function, an
// array, a Map, a Set and a RegExp. That is the silent fallback the house rules
// rank below a refusal, and making this object real is what turned it from a
// missing feature into a hole: `f.toString` was already diagnosed by name from
// `Function.prototype`'s table one link BELOW here, while `f.valueOf` — one
// link ABOVE — answered `undefined`.
//
// Skipping the intermediate prototype is exact rather than an approximation,
// and the reason is a property of those tables rather than luck. A name
// ECMA-262 puts on `Array.prototype`, `Function.prototype` or
// `RegExp.prototype` is either answered by that receiver's table or refused by
// name from it — which is why `Array.prototype.toString` is on its
// unimplemented list — so nothing that would SHADOW a member of this object
// can reach this step. What arrives here is what the intermediate does not
// define, which is what an ordinary walk would have brought here anyway.
//
// The receiver is threaded through so that an accessor found here would run
// against the value the program wrote rather than against this object. No
// member of `Object.prototype` is one today; passing it keeps that a fact about
// the members rather than an assumption of the walk.
Value rtObjectProtoMember(Rooted<Value>& receiver, const std::string& key) {
    Rooted<Value> proto{rtObjectPrototype()};
    Rooted<Value> keyStr{rtMakeString(key)};
    const Value found = proto.get().asObject<ObjectHeader>()->getProp(
        rtHeap(), keyStr, /*ic=*/nullptr, receiver.slot_ptr());
    // A miss here is the END of the chain — 20.1.3 fixes this object's own
    // [[Prototype]] at null — so it is also where a 20.1.3 member bronze has
    // not built is named, exactly as it is for a plain object.
    if (found.isUndefined()) rtObjectProtoCheckMissingMember(key);
    return found;
}

// The same step for `in`, which asks whether the member is THERE rather than
// what it is. One level and no walk: this object's [[Prototype]] is null, so
// its own properties are the whole of what the chain has left to offer.
bool rtObjectProtoHasMember(const std::string& key) {
    Rooted<Value> proto{rtObjectPrototype()};
    Rooted<Value> keyStr{rtMakeString(key)};
    auto* obj = proto.get().asObject<ObjectHeader>();
    uint32_t slot = 0;
    if (obj->shape && obj->shape->lookupProperty(keyStr.get().asString<StringHeader>(), slot)) {
        return true;
    }
    rtObjectProtoCheckMissingMember(key);
    return false;
}

}  // namespace bronze::runtime
