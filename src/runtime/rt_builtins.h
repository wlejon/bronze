#pragma once

#include <string>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/gc.h"
#include "runtime/native_fn_memo.h"
#include "runtime/object.h"
#include "runtime/selfhost.h"
#include "runtime/shape.h"
#include "runtime/string.h"
#include "runtime/value.h"

// The intrinsics: the namespace objects, the constructor objects, and the
// prototype method tables a program reaches through them.
//
// Each family owns its own translation unit and exposes exactly two things here:
// the object itself, and the miss check that keeps an unimplemented member loud
// instead of `undefined`. The tables stay beside the members they name, so a
// member that lands or leaves changes the file it is written in and not a
// registry somewhere else — what is declared here is only how the property path
// reaches them.

namespace bronze::runtime {

// A function's `.prototype`, created on first demand: a function that is
// never used as a constructor pays nothing for it. Allocates, so it takes the
// function through a root and the caller must re-derive any raw pointer
// afterwards.
void rtEnsureFunctionPrototype(Rooted<Value>& fnVal);
// Readies a function's own statics (its shape and overflow block, fn.h) for a
// write: a function lockdown hardened while it had none (fn.h,
// harden_on_write) is frozen and hardened for real here, so the write meets
// what lockdown would have left. Nothing else to do — the storage is the
// function's own — and it allocates nothing on the heap.
void rtEnsureFunctionProperties(Rooted<Value>& fnVal);
Value rtGlobalThisObject();
Value rtReflectNamespace();
Value rtDisposableConstructor(const std::string& name);
// `Date` (builtin_date.cpp). The constructor object for the global ladder, its
// identity and its construction for a subclass's `super()` (native_base.h), and
// the two questions the printing paths ask: is this a Date, and what does one
// print as. The BRAND itself and the instance's internal slots are
// builtin_date_internal.h's, because only the two Date translation units may
// read them.
Value rtDateConstructor();
bool rtIsDateConstructor(Value fn);
// 21.4.2.1 with NewTarget present: a Date on %Date.prototype%.
Value rtConstructDate(uint32_t argc, const uint64_t* argv);
// True — with `out` filled — for a Date. Neither allocates a JS value nor runs
// user code, which is what lets `console.log`'s inspect walk (whose whole
// contract is that it cannot move the heap) ask.
bool rtDateInspectText(Value v, std::string& out);
bool rtIsDateObject(Value v);
Value rtIntlNamespace();
bool rtFormatDateLocale(double tv, uint32_t argc, const uint64_t* argv, bool defaultDate,
                        bool defaultTime, Value& out);
// The builtin half of global resolution, shared by `bronze_global_get` and
// the global object's population (rt_object.cpp) so the two cannot drift.
bool rtResolveBuiltinGlobal(const std::string& keyStr, Value& out);
// The host-global registry's entries, for the same population. host_globals.h
// is the EXTERNAL surface (registration and lookup); enumeration is internal.
const std::vector<std::pair<std::string, Value>>& rtHostGlobalEntries();
// Own-property lookup on the global object, for `bronze_global_get`'s
// user-defined-global fallback. Distinguishes an absent name from one
// assigned `undefined`, which the fallback needs and a plain read cannot give.
bool rtGlobalThisOwnLookup(const std::string& name, Value& out);

// What a bare BUILTIN name reads (9.1.1.4.6, the object record of the global
// environment): the global object's own property of that name. The realm
// populates it with the builtin (Realm::initGlobalObject), so this answers
// the builtin until a program writes `globalThis.Math = m`, and `m` after.
// `cacheable` is false for an accessor, whose getter answers every read.
// False when the property is gone, and the caller answers the builtin.
bool rtGlobalObjectBinding(const std::string& name, Value& out, bool& cacheable);

// Called before a write, define or delete of `key` on an object whose shape
// is marked `used_as_prototype` — which every realm's global object is, so no
// set site ever caches a slot of it and every write reaches the runtime. On a
// global object and a builtin name, the module global-read cells go back to
// holes: they cached the old binding.
void rtNoteGlobalObjectWrite(const struct ObjectHeader* obj, PropertyKey key);

// The root shapes of this thread's global objects, which the write paths ask
// about before calling the note above: a marked shape is any prototype's, and
// a class's method definitions are thousands of writes that must not each
// pay the realm search. A root shared with other objects (a host's custom
// global) only sends their writes to the exact test.
void rtWatchGlobalObjectRoot(const Shape* root);
extern thread_local std::vector<const Shape*> t_globalObjectRoots;
inline bool rtMaybeGlobalObjectShape(const Shape* shape) noexcept {
    if (!shape->used_as_prototype) return false;
    for (const Shape* root : t_globalObjectRoots) {
        if (root == shape->root) return true;
    }
    return false;
}

void rtBumpGlobalReadEpoch() noexcept;
// A shape-chain global object takes a new shape (an add, a move to dictionary
// mode): its slots may move with it, so the inline global-read cells, which
// hold slot addresses, retire (rt_global_cache.cpp). Asked where the paths
// already ask `used_as_prototype`, which every global object's shape is.
inline void rtNoteGlobalShapeChange(const Shape* shape) noexcept {
    if (rtMaybeGlobalObjectShape(shape)) rtBumpGlobalReadEpoch();
}

// 10.2.9 SetFunctionName and 10.2.10 SetFunctionLength, filled in from the key
// index the creator was given. `BRONZE_ABI_FN_NAME_NONE` leaves both absent.
void rtSetFunctionNameAndLength(struct FunctionHeader* fn, uint32_t nameKey, uint32_t length);

// A NATIVE builtin as a function object, interned by code pointer, carrying
// the `name` (10.2.9) and `length` (10.2.10) its ECMA-262 clause gives it.
//
// The two are SEPARATE arguments from `arity` because they are separate
// facts: `arity` in the tables these are built from is the count a short call
// is padded to, which is not 10.2.10's `length` (`Object.assign` pads to 0 and
// has length 2; `Array` pads to 0 so `new Array(3)` is three holes, and has
// length 1). `length` is the clause's number, read off the clause, and `name`
// is the clause's property key — `"get size"` for an accessor's getter (10.2.9
// step 5), `""` for the anonymous ones such as %ThrowTypeError%.
//
// Interning is by code pointer, so the FIRST creation names the object and a
// later call for the same code pointer changes nothing — which is the right
// answer for the aliases the language makes one object (`Set.prototype.keys`
// IS `values`, named "values"; `Array.prototype[Symbol.iterator]` IS `values`).
// The table that lists the canonical name therefore has to be the one that
// creates first, or list the canonical spelling first.
void rtRegisterNativeDisplayName(const void* code, const char* displayName);
const char* rtGetNativeDisplayName(const void* code);
uint64_t rtNativeDisplayNameGen() noexcept;

inline Value rtNativeFunction(bronze_fn_code code, uint32_t arity, const char* name,
                              uint32_t length, const char* qualifiedName = nullptr) {
    if (code) {
        if (qualifiedName) {
            rtRegisterNativeDisplayName(reinterpret_cast<const void*>(code), qualifiedName);
        } else if (name && name[0] != '\0') {
            rtRegisterNativeDisplayName(reinterpret_cast<const void*>(code), name);
        }
    }
    return rtNativeSingleton(code, arity, name, length);
}

// The nameless form: the function object for `code` with no `name` and no
// `length` recorded (`f.name` reads "" and `f.length` 0, and neither is an own
// key). For a native that is NOT a program-visible builtin — a test
// scaffold's comparator, a callback the runtime hands itself — and for
// re-finding an already-named one where the caller has no table row in hand;
// an already-interned code pointer keeps the name it was created with.
inline Value rtNativeFunction(bronze_fn_code code, uint32_t arity) {
    return rtNativeSingleton(code, arity, nullptr, 0);
}

// ---- builtin namespaces ---------------------------------------------------
// Each family owns its own translation unit and exposes exactly two things:
// the namespace object, and the miss check that keeps an unimplemented
// member loud instead of `undefined`.

Value rtMathObject();
// The Math member whose native `code` is ("floor"), or nullptr: how a harvest
// names a callee that is a Math function (ic_harvest.cpp, the `intrinsic:`
// callee names of docs/type-feedback.md).
const char* rtMathNativeName(const void* code);
const char* rtNumberNativeName(const void* code);
const char* rtArrayNativeName(const void* code);

// The `performance` namespace (W3C hr-time-3), built once on first use like
// `Math`. Only `now()` is real; the User Timing surface around it is a named
// refusal, because a mark buffer needs a host bronze does not have.
Value rtPerformanceNamespace();
Value rtConsoleNamespace();
void rtInstallUint8ArrayBase64Hex(Rooted<Value>& ctor, Rooted<Value>& proto);

// The `Atomics` namespace object (ECMA-262 25.4), built once on first use like
// `Math`. Each of the receiver-gated `*CheckMissingMember` refusals below answers
// whether it CLAIMED the receiver — whether this object is the singleton whose
// absent members it diagnoses from a C table. The read path's negative inline
// cache needs that answer: an entry saying "absent" is keyed on the receiver's
// SHAPE, and a shape is not an identity, so caching one for a claimed receiver
// could let a later read of the same shape skip a diagnostic this call made.
// The claim is the identity test the refusal already performs, returned rather
// than restated, so the two can never disagree.
Value rtAtomicsObject();
bool rtMathCheckMissingMember(Value obj, const std::string& key);
bool rtPerformanceCheckMissingMember(Value obj, const std::string& key);

Value rtObjectNamespace();
bool rtObjectKeysIsPristine(Value ctorVal);
bool rtObjectCheckMissingMember(Value obj, const std::string& key);

// `Object.prototype`: the intrinsic every plain object's chain ends at, and a
// real object rather than a table consulted beside the chain — so a program can
// hold it, compare it, and add to it. `rtPlainObjectShape` names it as the
// prototype of every `{}`, which is the one edge that makes it the value model
// rather than a builtin.
//
// Reentrancy: this and `rtObjectNamespace` above reference each other
// (`Object.prototype.constructor` and `Object.prototype`), so both are built by
// one initializer and either accessor triggers it.
Value rtObjectPrototype();
// The same object without building it: `undefined` before the first ask. For
// a caller that must not allocate, and for which an intrinsic not built yet
// can have been given nothing.
Value rtObjectPrototypeIfBuilt();

// The members of `Object.prototype` (builtin_object_proto.cpp), installed onto
// the object builtin_object.cpp allocates. Two files for one pair of intrinsics
// because 20.1.2.1 and 20.1.3.1 make the namespace and the prototype each
// other's property, so one initializer has to hold both — the arrangement
// `String.prototype`'s members already reach their object through.
void rtInstallObjectProtoMethods(Rooted<Value>& proto);

// The miss check for a plain object's prototype chain: a name 20.1.3 defines
// and bronze has not built. Reached only after the whole chain misses, which is
// why it is safe to apply to every plain object — a program's own property of
// the same name is found first and never reaches here.
void rtObjectProtoCheckMissingMember(const std::string& key);

// The rest of the chain for a receiver with NO SHAPE — a function, an array, a
// Map, a Set, a RegExp, a typed array, an ArrayBuffer, a DataView, a number, a
// symbol. Each answers its members from a C table standing in for a prototype
// object bronze has not built, and before this step the search ended at that
// table: `f.hasOwnProperty` read `undefined` while `f.toString`, one link
// nearer, was diagnosed by name.
//
// Called at the TAIL of each receiver's own lookup, after its table has both
// answered and refused, so a member the intermediate prototype defines still
// shadows this object's. builtin_object_proto.cpp says why skipping the
// intermediate is exact. `undefined` means the whole chain missed, and the
// named refusal for an unimplemented 20.1.3 member has already fired.
//
// A module namespace is NOT a caller: 10.4.6.1 fixes its [[Prototype]] at null,
// so its own exports really are the end of its chain.
Value rtObjectProtoMember(Rooted<Value>& receiver, const std::string& key);
bool rtObjectProtoHasMember(const std::string& key);

// `[Symbol.toStringTag]: tag`, as the non-enumerable data property every clause
// that defines one asks for (21.3.1.9 for `Math`, 25.5.3 for `JSON`, 27.5.1.5
// for %GeneratorPrototype%, and the iterator prototypes' own clauses). It lives
// beside `Object.prototype.toString`, which is the only thing that reads it,
// so an object that carries a tag and the code that consults one cannot drift
// about what the property is called or how it is defined.
//
// Non-enumerable is not tidiness: these are prototype and namespace objects,
// and `for-in` walks a chain — an enumerable tag on %IteratorPrototype% would
// appear in every for-in over every iterator in the program. Non-writable and
// configurable are the other two attributes every one of those clauses gives
// it, so `Map.prototype[Symbol.toStringTag] = "x"` is a refused write (a
// TypeError in strict code) while `Object.defineProperty` can still replace
// it.
void rtDefineToStringTag(Rooted<Value>& obj, const char* tag);

// `get [@@species]() { return this }` as a real accessor on a constructor's
// own properties (23.1.2.5, 24.1.2.2, 27.2.4.6 and the rest: `{ [[Enumerable]]: false,
// [[Configurable]]: true }`, no setter), so `Object.getOwnPropertyDescriptor
// (C, Symbol.species)` describes it and a subclass reaches it through the
// static chain `extends` builds — which is what makes `A[@@species]` answer
// `A`.
void rtDefineSpeciesGetter(Rooted<Value>& ctor);

// The intrinsics a function of a NON-ORDINARY form reports (27.3, 27.4, 27.7):
// its `constructor` — %GeneratorFunction%, %AsyncFunction% or
// %AsyncGeneratorFunction% — and its [[Prototype]], which is that
// constructor's `prototype` object. Both answer `undefined` for an ordinary
// function, whose answers are `Function` and %Function.prototype% and are
// given elsewhere.
Value rtFunctionKindConstructor(Value fnVal);
Value rtFunctionKindPrototype(Value fnVal);
// The three [[Prototype]] objects above by index — 0 %GeneratorFunction.prototype%,
// 1 %AsyncFunction.prototype%, 2 %AsyncGeneratorFunction.prototype% — built on
// first ask, for lockdown, which has no function of the kind to ask with.
// `undefined` past the last.
Value rtFunctionKindIntrinsic(uint32_t index);

// An inherited member read off one of those three prototype objects. Each is
// an ordinary object whose [[Prototype]] is %Function.prototype%, a function
// object — a link the plain-object walk will not cross, so `call`, `toString`,
// `length`, `hasOwnProperty` all missed. This answers the miss the way the
// chain would: 20.2.3's members from %Function.prototype%'s own box (with this
// object as the receiver), `length` 0 and `name` "" as that intrinsic carries
// them, and %Object.prototype% past it. Claims only those exact objects, and
// only once one has been built; `false` for every other value.
bool rtFunctionKindInheritedMember(Rooted<Value>& obj, StringHeader* keyHeader,
                                   const std::string& key, Value& out);

// ---- the primitive wrappers (builtin_wrappers.cpp) --------------------------

// A native method installed on an intrinsic PROTOTYPE object. The tables stay
// beside the members they name — `String.prototype`'s plain members in
// builtin_string.cpp, its pattern-taking ones in builtin_string_regexp.cpp — so
// a member that lands or leaves changes the file it is written in and not a
// registry somewhere else.
//
// `arity` is the count a short call is padded to (0 for a variadic); `length`
// is 10.2.10's number, read off the member's clause. Every method table in the
// runtime carries both columns for the reason `rtNativeFunction` gives.
//
// A row whose builtin is written in JavaScript (selfhost.h) names it in
// `selfHosted` and has no `code`: its object, name and length are the
// library's, and rtMethodFunction hands either kind out.
struct NativeMethod {
    const char* name;
    bronze_fn_code code;
    uint32_t arity;
    uint32_t length;
    const char* qualifiedName = nullptr;
    SelfHosted selfHosted = SelfHosted::None;
};

// The function object a NativeMethod row stands for.
inline Value rtMethodFunction(const NativeMethod& m) {
    if (m.selfHosted != SelfHosted::None) return rtSelfHostedFunction(m.selfHosted);
    return rtNativeFunction(m.code, m.arity, m.name, m.length, m.qualifiedName);
}

// Define each as a NON-ENUMERABLE own property. That attribute is not tidiness:
// `for-in` walks the prototype chain, so one enumerable member on
// `String.prototype` would appear in every for-in over every string in the
// program (22.1.3, 20.3.3).
void rtDefineMethods(Rooted<Value>& proto, const NativeMethod* methods, size_t count);
void rtInstallStringMethods(Rooted<Value>& proto);
void rtInstallStringPatternMethods(Rooted<Value>& proto);
void rtInstallNumberMethods(Rooted<Value>& proto);

// `String.prototype`, `Boolean.prototype` and `Number.prototype`: real objects
// on the real chain, which a primitive reaches by the ordinary prototype walk
// rather than through a table consulted beside it. A program can hold any of
// them, compare it, add to it and pass its methods to `.call` — where an
// array's and a function's members are still handed out BESIDE the value.
//
// `Symbol.prototype` is the fourth and lives in symbol.h, because 20.4.3 makes
// it an ordinary object rather than a wrapper.
Value rtStringPrototype();
Value rtStringPrototypeIfBuilt();
class Shape* rtStringPrimitiveIcShape();
class Shape* rtStringPrimitiveIcShapeIfBuilt();
Value rtBooleanPrototype();
Value rtNumberPrototype();

// The String (10.4.3), Boolean (20.3) and Number (21.1) exotic objects: a plain
// object with one internal slot holding the wrapped primitive, and the matching
// intrinsic on its chain.
Value rtMakeStringWrapper(Rooted<Value>& str);
Value rtMakeBooleanWrapper(bool value);
Value rtMakeNumberWrapper(double value);
// 20.4.3 / 21.2.3: a Symbol object and a BigInt object, the [[SymbolData]] and
// [[BigIntData]] boxes 7.1.18 ToObject and `Object(x)` build. Same brand and
// slot as the three above; the chain is %Symbol.prototype% or
// %BigInt.prototype%, each an ordinary object with no slot of its own.
Value rtMakeSymbolWrapper(Rooted<Value>& sym);
Value rtMakeBigIntWrapper(Rooted<Value>& big);

// 7.1.18 ToObject: the object itself, a wrapper for a primitive that boxes,
// and for `undefined` and `null` a TypeError with `undefined` returned.
Value rtToObject(Value v);

// The [[StringData]] / [[BooleanData]] / [[NumberData]] / [[SymbolData]] /
// [[BigIntData]] of a wrapper; false for every other value. The brand is the
// internal-slot count paired with the slot's type — builtin_wrappers.cpp says
// why it is not the (prototype, count) pair an iterator object uses.
bool rtStringWrapperData(Value v, Value& out);
bool rtBooleanWrapperData(Value v, Value& out);
bool rtNumberWrapperData(Value v, Value& out);
bool rtSymbolWrapperData(Value v, Value& out);
bool rtBigIntWrapperData(Value v, Value& out);

// 22.1.3.35 thisStringValue / 20.3.3.3 thisBooleanValue / 21.1.3's
// thisNumberValue / 20.4.3.4 thisSymbolValue / 21.2.3.4 thisBigIntValue: the
// primitive itself, or a wrapper's slot. False for anything else, which the
// caller reports as the TypeError those clauses name.
bool rtThisStringValue(Value self, Value& out);
// The receiver of every String.prototype member except toString and valueOf
// (which are thisStringValue above): 22.1.3's RequireObjectCoercible, then
// ToString. A primitive string is itself, with no call. Null and undefined
// answer false, for the caller to report as a TypeError. Anything else is
// converted, which can run user code (an object's toString or
// @@toPrimitive), so the caller roots `out` before it allocates.
bool rtStringMethodThis(Value self, Value& out);
bool rtThisBooleanValue(Value self, Value& out);
bool rtThisNumberValue(Value self, Value& out);
bool rtThisSymbolValue(Value self, Value& out);
bool rtThisBigIntValue(Value self, Value& out);

// One code unit of a string, as a String of length 1 — 10.4.3.5's answer, and
// the value `s[i]` is. `undefined` past the end. ALLOCATES.
Value rtStringCharAsString(Value str, uint32_t index);

// 7.1.1's answer for a primitive WRAPPER, without running the algorithm:
// OrdinaryToPrimitive would call `valueOf`, and for a pristine wrapper that
// call answers exactly the internal slot. False for every other object, so the
// caller's named error for the general algorithm stands.
//
// It is what a site that CANNOT call `rtToPrimitive` uses instead — the one
// that is allocation-free and cannot raise. `valueToString` (rt_convert.cpp) is
// the last such site: console.log reaches it, and a wrapper it prints must not
// become a call into user code. Every conversion a program spells runs the real
// algorithm and never comes here.
bool rtWrapperPrimitive(Value v, Value& out);

// An own property 10.4.3 gives a String, computed from the CHARACTERS rather
// than from an object. `writable` and `configurable` are false for every one of
// them, so `enumerable` is the only attribute that varies: an index is
// (10.4.3.5), `length` is not (10.4.3.4).
struct StringOwnProperty {
    Value value;
    bool enumerable;
};

// 10.4.3.5 StringGetOwnProperty plus 10.4.3.4's `length`, asked of the string
// ITSELF. Both a primitive string and the String exotic object ToObject would
// build answer from exactly this, which is why it is one function — and it is
// what lets `Object.hasOwn("ab", 0)` and `Object.getOwnPropertyNames("ab")`
// answer without allocating a box to read a constant off it. ALLOCATES (an
// index property's value is a fresh one-code-unit string).
bool rtStringDataOwnProperty(Value str, const std::string& key, StringOwnProperty& out);
// The same question with no value produced and so no allocation, for the
// callers that only need to know whether the key names one.
bool rtStringDataHasOwnKey(Value str, const std::string& key);

// The same, for a receiver that is the exotic OBJECT: unwraps [[StringData]]
// and asks the above. False means "not an own property of this exotic object",
// which is the fall-through to the ordinary lookup that 10.4.3 requires.
// ALLOCATES.
bool rtStringExoticOwnProperty(Value obj, const std::string& key, Value& out);

// Is `key` an own property of this [[StringData]], and therefore one a write
// cannot change? 10.4.3 makes every one of them — each index (10.4.3.5) and
// `length` (10.4.3.4) — non-writable and non-configurable, so the write is a
// no-op in sloppy code and a TypeError in strict (13.15.2 PutValue step 6.d,
// through 10.1.9.2's false). CopyDataProperties passes `strict` true whatever
// mode its caller is in, because 7.3.25 step 5.c.ii spells `Set(to, key, v,
// true)`.
//
// True means the write is REFUSED, whether or not it threw. It has to be asked
// ahead of the ordinary property path: a wrapper is a plain object with a
// shape, so `setProp` would store a slot under "0" happily — and every read
// consults 10.4.3.5 first, so nothing could ever observe it. A property that
// exists and cannot be read is the worse half of a wrong answer.
bool rtStringDataWriteRefused(Value stringData, const std::string& key, bool strict);

// Refuse `operation` by name when `v` is a String object with characters in it.
// 10.4.3.3 OwnPropertyKeys puts index properties ahead of the ordinary own
// keys, and bronze answers those on the property path only — so every
// own-key operation would report an object with no indices, which is a wrong
// answer rather than a missing one (cases/blocked/string_object_own_keys.js).
void rtCheckStringExoticOwnKeys(Value v, const char* operation);

// `new String(x)` / `new Boolean(x)`. True — with `out` set — when `fn` is one
// of the two; `bronze_construct` has nothing else to do for them, since the
// wrapper IS the instance rather than something a body fills in.
bool rtConstructPrimitiveWrapper(Value fn, uint32_t argc, const uint64_t* argv, Value& out);

// 21.1.1.1's body as a conversion, and its step 1 pulled out so the `new` form
// can run the same one. `rtNumberValueOfArgument` is ToNumeric, exception
// included: a SYMBOL is the TypeError 6.1.5.1 names, THROWN here where
// `rtToNumber` can only be fatal.
uint64_t rtNumberConstructorBody(uint64_t env, uint64_t thisBits, uint32_t argc,
                                 const uint64_t* argv);
Value rtNumberValueOfArgument(Value v);
// 21.1.2's fourteen own properties of `Number`, as non-enumerable own
// properties of the function object. Idempotent; `rtNativeFunction` interns on
// the code pointer, so every route reaches the one object.
void rtInstallNumberStatics(Rooted<Value>& fn);

// The four function properties of the global object that ECMA-262 19.2
// defines over numbers: `isNaN`, `isFinite`, `parseInt`, `parseFloat`.
// `undefined` for any other name. They live beside the `Number` statics
// because two of them ARE the `Number` statics, interned by code pointer.
Value rtGlobalNumericFunction(const std::string& name);

// A name 21.1.3 defines on `Number.prototype` and bronze has not built,
// diagnosed rather than read as `undefined`. Asked only after the intrinsic
// itself has missed.
void rtCheckNumberProtoMember(const std::string& key);

Value rtJsonNamespace();
bool rtJsonCheckMissingMember(Value obj, const std::string& key);
Value rtJsonParse(std::string_view utf8);

// 25.5.2 SerializeJSONProperty over the root, which is what `JSON.stringify`
// is. Separate from the namespace object because it is a pinned BYTE FORMAT
// with its own file, and deliberately not the one `console.log` uses.
// `undefined` for a root the algorithm omits.
Value rtJsonStringify(Value value, Value replacer, Value space);

// `Map` / `Set` (builtin_map.cpp), by the name lowering resolved. `undefined`
// for anything else. The first call builds both intrinsics — the prototype
// objects, the brands, the instance shapes.
Value rtMapConstructor(const std::string& name);
// `"Map"` / `"Set"` when this function object IS one of the two constructors,
// else nullptr. By code pointer, so it never builds anything.
const char* rtMapConstructorName(Value fn);
// Is `v` a Map or a Set — an object carrying [[MapData]] under one of the two
// brands? A WeakMap, a WeakSet and an object built with `Object.create(
// Map.prototype)` all answer false, which is what keeps
// `Map.prototype.get.call(weakMap, k)` the TypeError 24.1.3.6 names. The
// other two ask one brand each: a method's RequireInternalSlot is one of
// those, never the pair.
bool rtIsMapOrSet(Value v);
bool rtIsMapKind(Value v);
bool rtIsSetKind(Value v);
// A fresh empty Map / Set with the intrinsic prototype — what a runtime path
// that produces one (`Map.groupBy`, the set operations) builds. The shape form
// is for a construction, where NewTarget's `instance_shape` decides the
// [[Prototype]] (runtime/native_base.h). All three ALLOCATE.
Value rtNewMap();
Value rtNewSet();
Value rtNewMapWithShape(class Shape* shape, bool isSet);
bool rtTryFastConstructCollection(Value fnVal, uint32_t argc, const uint64_t* argvBits,
                                  uint64_t& outBits);
// Is `fn` the intrinsic default iterator method of a Map (%Map.prototype.entries%,
// 24.1.3.12) or of a Set (%Set.prototype.values%, 24.2.3.11)? What for-of asks
// before stepping a collection's entry table directly instead of running the
// protocol: the cursor kinds are an implementation of exactly that function,
// and a program that put anything else at `[Symbol.iterator]` gets its
// iterator called. Reads two words, allocates nothing.
bool rtIsIntrinsicCollectionIterator(Value fn, bool isSet);

// ECMA-262 24.2.4's set operations (builtin_set_ops.cpp), as the table beside
// their bodies, from which `Set.prototype` is populated — the seven live in
// their own file because they are the only members of a Set that read a SECOND
// collection, through the set-like protocol rather than another Set's table.
const NativeMethod* rtSetOperationMethods(size_t& count);

// `WeakMap` / `WeakSet` (builtin_weak_map.cpp), in exactly the Map/Set
// arrangement: a constructor by name for the global ladder, the constructor's
// name back from the function object, the brand tests, and the allocators a
// construction and a test use.
Value rtWeakCollectionConstructor(const std::string& name);
const char* rtWeakCollectionConstructorName(Value fn);
bool rtIsWeakMapObject(Value v);
bool rtIsWeakSetObject(Value v);
Value rtNewWeakMap();
Value rtNewWeakSet();
Value rtNewWeakCollectionWithShape(class Shape* shape, bool isWeakSet);
// The `get` / `has` natives a harvest names by code (ic_harvest.cpp calleeOf:
// `intrinsic:Map.get`, ...), nullptr for any other code; and the weak half of
// `collection.op` (builtin_map.cpp bronze_collection_op).
const char* rtCollectionNativeName(const void* code);
const char* rtWeakCollectionNativeName(const void* code);
uint64_t rtWeakCollectionOp(uint64_t recv, uint64_t key, uint32_t op);
uint64_t rtWeakCollectionSet(uint64_t recv, uint64_t key, uint64_t val, uint32_t op);

// One typed-array element as a JS value, and one store into one
// (builtin_typed_array.cpp). They exist as a pair because the two BigInt views
// answer BigInts where the other ten answer Numbers, and every read and write
// path in the runtime — the keyed fast path, the computed path, `from`, `of`,
// construction from an array-like — has to make the same distinction. One
// funnel, so none of them can come to believe every element is a double.
//
// The read ALLOCATES for a BigInt kind; the write runs ToNumber or ToBigInt and
// so can run user code and can throw, which is why it takes the view rooted.
Value rtTypedArrayElement(Value viewVal, uint32_t index);
void rtTypedArraySetElement(Rooted<Value>& view, uint32_t index, Value value);
// An index no view has (a length is below 2^32-1): rtTypedArraySetElement
// with it converts the value and stores nothing — the discarded store of an
// invalid numeric index (10.4.5.16).
inline constexpr uint32_t kNoTypedArrayIndex = 0xFFFFFFFFu;

// Rows of builtin_array.cpp's method table whose bodies live in a translation
// unit of their own — `sort` (builtin_array_sort.cpp) and the three iterator
// methods (builtin_array_iterator.cpp). Declared here so the table stays the
// ONE list of what Array.prototype implements; rt_prop.cpp also hands
// `rtArrayValuesBuiltin` out as `[Symbol.iterator]`, which 23.1.3.41 makes
// the SAME function object — an identity the code-pointer intern table gives
// for free.
uint64_t rtArraySortBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t rtArrayToLocaleStringBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc,
                                      const uint64_t* argv);
uint64_t rtArrayToStringBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc,
                                const uint64_t* argv);
uint64_t rtArrayValuesBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc,
                              const uint64_t* argv);
uint64_t rtArrayKeysBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t rtArrayEntriesBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc,
                               const uint64_t* argv);
uint64_t rtObjectProtoToString(uint64_t env, uint64_t thisBits, uint32_t argc,
                               const uint64_t* argv);

// ECMA-262 7.3.35 GroupBy's two members, both in builtin_group_by.cpp because
// they are one operation with keyCoercion flipped. Declared here so the tables
// that publish them — `Object`'s static list in builtin_object.cpp and the
// `Map` constructor's own-member answer in builtin_map.cpp — each stay the one
// list of what their intrinsic implements.
uint64_t rtObjectGroupBy(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);
uint64_t rtMapGroupBy(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

// The array-like protocol (builtin_constructors.cpp): does this value have an
// @@iterator (23.1.2.1 step 3's GetMethod), how long is it (7.3.18
// LengthOfArrayLike) and what is at index i. `Array.from` is where the two
// protocols first had to be told apart; `Function.prototype.apply`,
// `Reflect.apply` and the typed-array constructors ask the same question, and
// ask it here so four callers cannot disagree about `{length: 2}`.
bool rtHasIteratorMethod(Rooted<Value>& src, Rooted<Value>* methodOut = nullptr);
uint64_t rtLengthOfArrayLike(Rooted<Value>& src);  // up to 2^53 - 1
uint32_t rtArrayLikeLength(Rooted<Value>& src);    // at most 2^32 - 1 of them
// Whether an Array can be this long; answers false having thrown a RangeError.
bool rtCheckNewArrayLength(uint64_t length);
Value rtArrayLikeElement(Rooted<Value>& src, uint32_t index);

// The bound on an argument list built from an array-like. Answers false having
// thrown a RangeError that names the count and the limit.
constexpr uint32_t kMaxAppliedArguments = 65535;
bool rtCheckAppliedArgumentCount(uint32_t count, const char* member);

// The `Array.prototype` OBJECT — the value the expression denotes, built from
// the same method table an array answers beside itself, never a link on any
// array's chain (builtin_array.cpp's comment above it says why both halves
// hold). The identity test and the miss check exist for the two paths a plain
// object takes: a write to it is declined as any frozen intrinsic declines
// one (lockdown.h), and a
// full-chain read miss on it is diagnosed against the Array unimplemented
// table rather than read as `undefined` (rt_prop.cpp).
Value rtArrayPrototypeObject();
// 28.1.11 Reflect.ownKeys of an object, as an array.
Value rtReflectOwnKeys(Rooted<Value>& target);
Value rtArrayPrototypeObjectIfBuilt();  // rtObjectPrototypeIfBuilt's terms
Value rtArrayValuesFnIfBuilt();
void rtPublishArrayValuesFn(Value fn);
void rtResetArrayValuesFnCache();
bool rtIsArrayPrototypeObject(Value v);
bool rtArrayPrototypeCheckMissingMember(Value obj, const std::string& key);

// `String.prototype[Symbol.iterator]` (22.1.3.36), installed by
// builtin_wrappers.cpp's intrinsic initializer beside the string methods.
void rtInstallStringIterator(Rooted<Value>& proto);
bool rtStringIteratorPristine();

// `Function.prototype.bind` (20.2.3.2) and the bound function's brand
// (builtin_function_bind.cpp). The state accessor is what `bronze_construct`
// unwraps a bound layer with: 10.4.1.2 constructs the TARGET — bound args
// prepended, [[BoundThis]] ignored — so the instance's prototype is the
// ultimate target's.
uint64_t rtFunctionBindBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc,
                               const uint64_t* argv);
bool rtBoundFunctionState(Value fn, Value& target, Value& boundThis, Value& boundArgs);

// `Function` and `Function.prototype` (builtin_function.cpp).
Value rtFunctionConstructorObject();
// %ThrowTypeError% (10.2.4.1): the one function behind `Function.prototype`'s
// `caller` and `arguments` and a strict `arguments.callee`.
Value rtThrowTypeErrorFunction();
Value rtFunctionPrototypeObject();
Value rtFunctionPrototypeIfBuilt();
bool rtIsFunctionConstructor(Value fn);

// 19.2.1 `eval` (builtin_function.cpp, beside the Function constructor whose
// dynamic-code story it shares). A body rather than an accessor because
// builtin_number.cpp's global-function table takes its address at static
// initialization; the table row is what makes `eval` a provided global.
uint64_t rtGlobalEvalBody(uint64_t env, uint64_t thisBits, uint32_t argc, const uint64_t* argv);

// ---- the global constructor objects -----------------------------

// `Array`, `String` and `Boolean`, by the name lowering resolved; `undefined`
// for anything else. Interned by code pointer, exactly as the typed-array
// constructors are, so the bare name and the `constructor` back-pointer below
// are one object.
Value rtGlobalConstructor(const std::string& name);
Value rtArrayConstructorObject();
Value rtStringConstructorObject();
Value rtBooleanConstructorObject();
Value rtNumberConstructorObject();

// A member read on one of those constructor objects. True — with `out` set —
// only when it was answered; a name ECMA-262 defines and bronze has not built
// is diagnosed here and never returns, and everything else falls through to the
// ordinary function-member path so `Array.call` keeps its own diagnosis.
bool rtGlobalConstructorMember(Value fn, const std::string& key, Value& out);

// The exotic method-IC latch's witness: does (ctorCode, key) name a static of
// one of those constructors whose body IS calleeCode? A pure walk over the
// same C tables the read above answers from — no interning, no allocation —
// so the latch can ask it with raw pointers in hand. What makes the latched
// entry sound is the read path's ORDER: the statics table is consulted first
// on the function-receiver ladder, ahead even of the function's own shape, until
// the program writes to that constructor's statics; from then on the latch
// carries the prototype-mutation epoch, which every such write bumps.
bool rtGlobalConstructorStaticMatches(bronze_fn_code ctorCode, const std::string& key,
                                      bronze_fn_code calleeCode) noexcept;

// The statics half of that table, written into the constructor's own statics
// so that a SUBCLASS reaches it by the ordinary chain walk rather than by
// a code-pointer match it can never make — `class MyArr extends Array` must
// reach `Array.of` (runtime/native_base.h) — and off the SAME `kCtors` entry
// the read path answers from. False for a function that is not one of them.
// Done once per constructor (FunctionHeader::statics_materialized); from then
// on the function's own statics are where they live and the table no longer
// answers them.
bool rtInstallGlobalConstructorStatics(Rooted<Value>& ctor);

// Every write the PROGRAM makes to a function's own properties — an
// assignment, a delete, a defineProperty, a freeze — goes through here before
// it touches the statics: a global constructor's table statics are written
// into them first, so `Array.isArray = f` replaces the one a read would find,
// and the prototype-mutation epoch is bumped so a method-call entry latched
// on the old one misses. For any other function it is
// rtEnsureFunctionProperties.
void rtPrepareFunctionOwnWrite(Rooted<Value>& fn);
// Whether the function's own shape holds the key, a string or a symbol.
bool rtFunctionShapeHolds(Value fn, Value key);
// Whether an object below `holder` may take a property of its own over the
// read-only one `holder` has (lockdown.h, the override mistake): a hardened
// one's that lockdown froze and that was writable until then, except a
// function's `name` or `length`, which one that was deleted
// leaves to %Function.prototype%'s.
bool rtShadowsReadOnly(Value holder, Value key);

// The name of the intrinsic this function object IS, or null for any other
// function. Two operations need to recognise one: `instanceof`, which cannot
// walk a prototype chain an array does not have, and `extends`, which must
// refuse a base whose instances it cannot actually produce.
const char* rtIntrinsicConstructorName(Value fn);
bool rtIntrinsicConstructorHasTableStatics(Value fn) noexcept;
bool rtIsArrayConstructor(Value fn);
bool rtOrdinaryHasInstance(Value ctor, Value obj);
uint64_t rtFunctionHasInstanceBuiltin(uint64_t env, uint64_t thisBits, uint32_t argc,
                                      const uint64_t* argv);

// The name of the intrinsic whose `new` form builds a primitive WRAPPER
// object, or null. `bronze_construct` dispatches on it rather than running the
// function body: a native constructor cannot see NewTarget through the uniform
// calling convention, so its body returns the primitive — which 13.3.5.1 then
// discards in favour of the plain instance. The wrapper has to be built instead
// of the instance, not after it.
const char* rtPrimitiveWrapperConstructorName(Value fn);

struct NewTargetScope {
    Rooted<Value> targetRoot_;
    NewTargetScope* prev_{nullptr};
    explicit NewTargetScope(Value target);
    ~NewTargetScope();
    static Value current();
};

// 7.3.15 Construct(F, argumentsList, newTarget) with a newTarget that may
// differ from F: `Reflect.construct`'s body, and where a Proxy's forwarded
// [[Construct]] sends its target (rt_reflect.cpp). `argv` must be rooted by
// the caller — the ordinary path allocates the instance before reading it.
uint64_t rtConstructWithNewTarget(Rooted<Value>& target, uint32_t count, const uint64_t* argv,
                                  Rooted<Value>& newTarget);

}  // namespace bronze::runtime
