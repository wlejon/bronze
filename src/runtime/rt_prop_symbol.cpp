// What a receiver with NO PROTOTYPE OBJECT answers for a WELL-KNOWN SYMBOL,
// and where a symbol-keyed read starts its walk.
//
// The seam is the key, not the receiver. rt_prop.cpp dispatches a STRING key on
// the receiver's kind, because each kind stores named properties somewhere
// different. A symbol key stores the same way everywhere — the receiver's own
// shape, found by `rtSymbolKeyHolder` — so the interesting question moves to the other
// end: `@@toStringTag`, `@@species`, `@@iterator`, `@@hasInstance` and the five
// string/regexp keys of 22.2.6 are properties of intrinsic PROTOTYPE OBJECTS
// that bronze does not build, so for an array or a RegExp there is no object
// for the walk to find them on, and this file stands in for those objects. A
// Map, a Set, the weak pair, a WeakRef, a FinalizationRegistry, a typed
// array, an ArrayBuffer and a DataView are NOT among them: each has a real
// prototype carrying its tag and its iterator, found by the ordinary walk.
//
// Nothing here overrides what a program installs. Every answer is guarded by
// "the receiver has no shape to have installed it on", or — for `@@species`,
// where the receiver is a CONSTRUCTOR and does have one — by an explicit walk
// for a user-defined key first. That is the whole correctness argument, and it
// is why the two probes are in one file rather than beside their receivers.

#include <string>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/namespace.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/regexp.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/symbol.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

// What a WELL-KNOWN symbol names on a receiver that carries no shape.
//
// `o[sym]` on a plain object or a function is a slot the shape decides, and
// needs nothing from here. An array, a string and a typed array
// have no own properties at all, so what `v[Symbol.iterator]` means for them is
// ECMA-262's answer rather than the object's — and it used to arrive through
// the string member tables purely because the key used to be the string
// `"@@iterator"`. This is the one place that sees both the receiver kind and
// the key, so it is where that answer moved to.
//
// `handled` separates "this receiver kind has no answer here" from "the answer
// is undefined", which are the same bits and different facts: only the first
// may fall through to the shape.
// 20.4.2.14 `@@toStringTag` for a receiver that has NO PROTOTYPE OBJECT to
// carry it.
//
// This is an approximation of the MECHANISM and not of the bytes: ECMA-262
// puts a tag on a prototype object, and for the kinds below bronze has none,
// so the property a walk would find is answered from the heap kind at the one
// place that sees both the receiver and the key. The byte-store family is not
// among them any more — `%TypedArray%.prototype`'s accessor (23.2.3.35),
// `ArrayBuffer.prototype`'s "ArrayBuffer" (25.1.6.6) and
// `DataView.prototype`'s "DataView" (25.3.4.25) are real properties of real
// objects on the receiver's chain.
//
// Nothing a program installs is overridden by this, because it answers only for
// receivers that have no shape to install anything on: a plain object's and a
// function's own `[Symbol.toStringTag]` is a slot, found by the ordinary walk
// that this function declines (`handled` stays false) to intercept.
//
// One of the answers is not an approximation at all: a module namespace's is an
// OWN property that 10.4.6.1 defines on the object itself.
//
// A PRIMITIVE is not this function's business any more. All four kinds reach a
// real intrinsic prototype now, and the walk below finds what that object
// carries — "Symbol" from `Symbol.prototype[@@toStringTag]` (20.4.3.6), and
// nothing from the other three, because 21.1.3, 22.1.3 and 20.3.3 define no tag
// and the language's answer really is `undefined`.
static Value toStringTagOf(Value objVal, bool& handled) {
    if (!objVal.isObject()) return Value::fromUndefined();
    switch (objVal.asObject<HeapObjectHeader>()->flags) {
        case ModuleNamespaceHeader::kFlags:
            handled = true;
            return rtMakeString("Module");
        case HeapKind::Function: {
            // 27.3.3.2, 27.4.3.2 and 27.7.3.2 put an own `@@toStringTag` on
            // %GeneratorFunction.prototype%, %AsyncGeneratorFunction.prototype%
            // and %AsyncFunction.prototype%, and an ORDINARY function's
            // prototype has none — so these three names and not a fourth. The
            // pair of bits is read rather than one, because an async generator
            // is both and answering "GeneratorFunction" for it was the visible
            // half of storing only one.
            const FunctionHeader* fn = objVal.asObject<FunctionHeader>();
            const bool gen = fn->isGeneratorFunction();
            const bool async = fn->isAsyncFunction();
            if (!gen && !async) return Value::fromUndefined();
            handled = true;
            if (gen && async) return rtMakeString("AsyncGeneratorFunction");
            return rtMakeString(gen ? "GeneratorFunction" : "AsyncFunction");
        }
        default:
            // An array, a function, a RegExp and a plain object: 23.1.3, 20.2.3,
            // 22.2.6 and 20.1.3 define no `@@toStringTag` at all, which is
            // exactly why 20.1.3.6 keeps a builtin-tag list for them.
            return Value::fromUndefined();
    }
}

// Does anything on this receiver's symbol-keyed storage OR the chain above it
// define `sym`? The own half is already probed before this dispatch runs
// (`bronze_elem_get`), so what this adds is the INHERITED half: `class C
// extends B` where `B` defines `static get [Symbol.species]` must reach B's
// accessor rather than the intrinsic answer below, and only a walk can tell.
// Allocates nothing — presence is the shape's answer, and the value is left to
// the ordinary walk that follows.
static bool symbolKeyOnChain(Value objVal, SymbolHeader* sym) {
    ObjectHeader* holder = rtSymbolKeyHolder(objVal);
    const PropertyKey key = PropertyKey::forSymbol(sym);
    for (uint32_t depth = 0; holder && depth < ObjectHeader::kMaxPrototypeDepth; ++depth) {
        PropertyInfo info;
        if (holder->shape && holder->shape->lookupProperty(key, info)) return true;
        // A function's statics chain links base classes; anything else walks
        // its shape's prototype links.
        holder = holder->header.flags == HeapKind::Function ? rtStaticsAncestor(holder, 1)
                                                            : holder->protoAncestor(1);
    }
    return false;
}

Value rtWellKnownSymbolMember(Rooted<Value>& obj, Rooted<Value>& key, bool& handled) {
    // Through ROOTS, not by value: the `rtSymbol*()` accessors this function
    // compares against intern their symbol on FIRST use, and the description is
    // a heap string — an allocation. A by-value receiver held across one of
    // those comparisons names a pre-collection address, and the checks below
    // then read a moved-out header: the first symbol-keyed read of a RegExp in
    // a process answered `undefined` under GC stress for exactly this reason.
    // Every read below goes through `.get()`, which is always current.
    handled = false;
    if (key.get().asSymbol<SymbolHeader>() == rtSymbolToStringTag()) {
        return toStringTagOf(obj.get(), handled);
    }
    if (key.get().asSymbol<SymbolHeader>() == rtSymbolSpecies()) {
        // Every intrinsic that defines one defines it the same way — 23.1.2.5,
        // 24.1.2.2, 24.2.2.2, 25.1.5.4, 27.2.4.6 and 23.2.2.4 are all
        // `get [@@species]() { return this }` — so the answer is the RECEIVER
        // and not the intrinsic. That is what makes a subclass its own species
        // without defining anything: `A extends Array` inherits the accessor
        // through its static chain and `A[@@species]` is `A`.
        //
        // `rtNativeBaseOf` is the "does this constructor inherit one" question
        // already answered for construction, so `Array`, `Map`, `Set`,
        // `Promise` and every class reaching one of them through `extends` are
        // one line rather than five predicates and a chain walk.
        //
        // `rtNativeBaseOf` BUILDS an intrinsic on first use to compare against,
        // and the receiver is read again afterwards — both by the chain walk and
        // by the answer itself — so `obj` being a root is what keeps every read
        // current. The other probes identify their constructor by code pointer
        // and allocate nothing.
        //
        // The byte-store family and `RegExp` are NOT answered here:
        // `%TypedArray%`, `ArrayBuffer`, `SharedArrayBuffer` and `RegExp`
        // carry 23.2.2.4, 25.1.5.3, 25.2.4.2 and 22.2.5.3 as real accessors
        // on their own boxes (rtDefineSpeciesGetter), which the twelve views
        // and every subclass reach through the static chain — and the walk
        // below finds them before this arm could. 25.3 defines no
        // `DataView[@@species]` at all.
        const uint8_t base = rtNativeBaseOf(obj.get());
        const bool inheritsSpecies = base != NativeBase::None && base < NativeBase::ArrayBuffer;
        if (inheritsSpecies && !symbolKeyOnChain(obj.get(), rtSymbolSpecies())) {
            handled = true;
            return obj.get();
        }
        return Value::fromUndefined();
    }
    if (key.get().asSymbol<SymbolHeader>() == rtSymbolHasInstance()) {
        // 20.2.3.6 is one of %Function.prototype%'s own statics
        // (builtin_function.cpp), which a function's own statics chain does
        // not reach — the chain `extends` links runs through base classes
        // only. So a function receiver reads it from %Function.prototype%
        // here, after a `static [Symbol.hasInstance]` anywhere on
        // its own chain has had the ordinary walk's say.
        if (obj.get().isObject() &&
            obj.get().asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
            !symbolKeyOnChain(obj.get(), rtSymbolHasInstance())) {
            handled = true;
            Rooted<Value> fpBox{rtFunctionPrototypeObject()};
            return fpBox.get().asObject<ObjectHeader>()->getProp(rtHeap(), key, /*ic=*/nullptr,
                                                                 obj.slot_ptr());
        }
        return Value::fromUndefined();
    }
    // 22.2.6's five SYMBOL-keyed members are own data properties of the real
    // `RegExp.prototype` (builtin_regexp_symbols.cpp), which the ordinary
    // walk finds through the shape a RegExp carries — nothing here.
    if (key.get().asSymbol<SymbolHeader>() != rtSymbolIterator()) return Value::fromUndefined();
    // A STRING is not this function's business: 22.1.3.36 puts its
    // `[Symbol.iterator]` on the real `String.prototype` object
    // (builtin_string_iterator.cpp), and the ordinary symbol-keyed walk below
    // this dispatch finds it there — `handled` stays false, exactly as it does
    // for every other member a string reaches through its intrinsic.
    if (!obj.get().isObject()) return Value::fromUndefined();
    switch (obj.get().asObject<HeapObjectHeader>()->flags) {
        case HeapKind::Array: {
            handled = true;
            // A subclass instance or an array given a prototype inherits its
            // `[Symbol.iterator]` from that chain, which may override it; the
            // chain's [[Get]] (with the array as receiver) answers, reaching
            // Array.prototype's own below it when nothing overrides.
            if (obj.get().asObject<ArrayHeader>()->reserved & ArrayHeader::kHasCustomPrototype) {
                Rooted<Value> proto{rtExoticSubclassPrototype(obj.get())};
                if (!proto.get().isObject()) return Value::fromUndefined();
                return rtGetWithReceiver(proto, key, obj);
            }
            // 23.1.3.41 makes it the same function object as
            // `Array.prototype.values` — an IDENTITY, not a twin, and it holds
            // because both routes intern on the one code pointer.
            Value fn = rtNativeFunction(rtArrayValuesBuiltin, 0, "values", 0);
            rtPublishArrayValuesFn(fn);
            return fn;
        }
        default:
            return Value::fromUndefined();
    }
}

// The object a receiver keeps SYMBOL-keyed properties on: itself, for every
// kind whose own shape lists its named properties (HeapKind::holdsNamedProperties).
ObjectHeader* rtSymbolKeyHolder(Value objVal) {
    if (!objVal.isObject()) return nullptr;
    HeapObjectHeader* hdr = objVal.asObject<HeapObjectHeader>();
    if (HeapKind::holdsNamedProperties(hdr->flags)) return reinterpret_cast<ObjectHeader*>(hdr);
    return nullptr;
}

// Where a symbol-keyed READ starts its prototype walk. It is deliberately NOT
// the function above, and the difference is the point: a primitive has no
// storage of its own to write a symbol-keyed property INTO, but it does have a
// chain to read one OFF — which is how `sym[Symbol.toStringTag]` reaches
// 20.4.3.6's "Symbol" on `Symbol.prototype`. One function serving both would
// make `sym[k] = v` write onto the intrinsic every symbol in the program
// shares.
//
// ALLOCATES, because the first read of any intrinsic builds it — so the caller
// roots its receiver and its key before asking, and the raw header the tail
// derives is read after everything that can move it.
Value rtSymbolReadStart(Value v) {
    if (v.isString()) return rtStringPrototype();
    if (v.isBool()) return rtBooleanPrototype();
    if (v.isNumber()) return rtNumberPrototype();
    if (v.isSymbol()) return rtSymbolPrototype();
    // The same road as the four above it, and the reason a BigInt needs it:
    // `Object.prototype.toString.call(1n)` reads @@toStringTag off the
    // receiver, and 21.2.3.5 puts "BigInt" on `BigInt.prototype`.
    if (v.isBigInt()) return rtBigIntPrototype();
    // An ordinary array's shape names no prototype (array.h), and its own
    // symbol keys are asked before this: its chain starts at
    // %Array.prototype%, which holds @@unscopables.
    if (v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        !(v.asObject<ArrayHeader>()->reserved & ArrayHeader::kHasCustomPrototype)) {
        return rtArrayPrototypeObject();
    }
    ObjectHeader* holder = rtSymbolKeyHolder(v);
    return holder ? Value::fromObject(holder) : Value::fromUndefined();
}

}  // namespace bronze::runtime
