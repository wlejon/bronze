// Object, array and function construction, the two class links, and the
// dynamic call path. Environment records are rt_env.cpp; property access
// itself is rt_prop.cpp; own-key names and `Object.keys` are
// rt_object_keys.cpp; the `Reflect` namespace is rt_reflect.cpp, whose
// members are forwards into the same funnels this file calls; typed arrays
// build themselves through ordinary constructor objects and so need nothing
// here.

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/bigint.h"
#include "runtime/env.h"
#include "runtime/callee_text.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/selfhost.h"
#include "runtime/gc.h"
#include "runtime/integrity.h"
#include "runtime/generator.h"
#include "runtime/iterator.h"
#include "runtime/map.h"
#include "runtime/namespace.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/proxy.h"
#include "runtime/profile.h"
#include "runtime/ic_log.h"
#include "runtime/promise.h"
#include "runtime/realm.h"
#include "runtime/regexp.h"
#include "runtime/root_remset.h"
#include "runtime/builtin_object.h"
#include "runtime/shape_cells.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/stack_locals.h"
#include "runtime/stack_trace.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"
#include "runtime/weak_ref.h"

namespace bronze::runtime {

thread_local NewTargetScope* g_topNewTarget = nullptr;

namespace {
// Per stack (runtime/stack_locals.h): the scopes nest with one stack's frames.
NewTargetScope*& topNewTargetRef() { return g_topNewTarget; }
NewTargetScope* noNewTarget() { return nullptr; }
[[maybe_unused]] const int g_topNewTargetLocal =
    registerStackLocalWord<NewTargetScope*, &topNewTargetRef, &noNewTarget>();
}  // namespace

NewTargetScope::NewTargetScope(Value target) : targetRoot_(target), prev_(g_topNewTarget) {
    g_topNewTarget = this;
}

NewTargetScope::~NewTargetScope() {
    g_topNewTarget = prev_;
}

// A native that reads this must be named in rtEntersWithoutScope (fn.cpp):
// compiled code enters the natives that do not without pushing a scope.
Value NewTargetScope::current() {
    return g_topNewTarget ? g_topNewTarget->targetRoot_.get() : Value::fromUndefined();
}

// The kind of a value, named. Diagnostics print this rather than raw bits:
// "attempted to call undefined" bisects to a construct, `fff6000000000000`
// bisects to nothing.
const char* valueKindName(Value v) {
    if (v.isNumber() || v.isInt32()) return "a number";
    if (v.isString()) return "a string";
    if (v.isBool()) return "a boolean";
    if (v.isNull()) return "null";
    if (v.isUndefined()) return "undefined";
    if (v.isHole()) return "the internal hole sentinel";
    if (v.isSymbol()) return "a symbol";
    if (v.isObject()) {
        switch (v.asObject<HeapObjectHeader>()->flags) {
            case 1: return "an array";
            case 2: return "a function";
            case TypedArrayHeader::kFlags:
                return v.asObject<TypedArrayHeader>()->kindName();
            case ArrayBufferHeader::kFlags: return "an ArrayBuffer";
            case DataViewHeader::kFlags: return "a DataView";
            default: return "an object";
        }
    }
    return "a value of an unknown kind";
}

static std::string_view latin1View(const StringHeader* s) {
    return std::string_view(s->latin1Data(), s->getLength());
}

// ECMA-262 10.2.5 MakeConstructor step 6: the object a constructor hands its
// instances carries a back-pointer to the constructor. Non-enumerable,
// because a `for-in` over an instance must not visit it and `Object.keys` on
// the prototype must not report it (the attributes 10.2.5 spells out).
//
// It is the link `new this.constructor()` reads — the prototype-style way to
// clone an object without naming its class, and three.js's `Box3.clone`,
// `BufferAttribute` and `AnimationUtils` all do exactly that. Without it the
// expression is `undefined is not a constructor`, which is a hard error but a
// wrong one: the language says the property is there.
//
// Assigning `Foo.prototype = {...}` afterwards drops it, which is also what
// the language says: the object the program supplied has whatever it has.
static void rtInstallPrototypeConstructor(Rooted<Value>& fnVal) {
    Rooted<Value> protoRoot{fnVal.get().asObject<FunctionHeader>()->prototype};
    Rooted<Value> key{rtMakeString("constructor")};
    // A DEFINITION: a base prototype's `constructor` must not be found and
    // written through when a derived prototype defines its own.
    protoRoot.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, fnVal,
                                                      /*ic=*/nullptr, /*enumerable=*/false,
                                                      /*defineOwn=*/true);
}

// A function's `.prototype` serves both as a constructor's instance prototype
// and as the target of `Foo.prototype.m =...`, and those must be the same
// object, so both go through here.
void rtEnsureFunctionPrototype(Rooted<Value>& fnVal) {
    FunctionHeader* fn = fnVal.get().asObject<FunctionHeader>();
    if (fn->prototype.isObject() && fn->instance_shape) return;
    if (fn->prototype_assigned && !fn->prototype.isObject()) return;

    // A function that already HAS a prototype object is missing only the
    // instance shape, and the missing half is the half to build. The two
    // conditions are separate because an INTRINSIC constructor is handed its
    // prototype directly (`Array.prototype` and its methods are built by
    // builtin_array.cpp, not by this function) and never gets a shape until
    // something `new`s it — so treating the pair as one condition replaced
    // %Array.prototype% with a fresh empty object the first time anything
    // asked, and `Array.prototype.map` went undefined after the first
    // `[].map(...)` in the program.
    if (fn->prototype.isObject()) {
        Rooted<Value> proto{fn->prototype};
        if (auto* protoHdr = proto.get().asObject<HeapObjectHeader>();
            HeapKind::shapeNamesPrototype(protoHdr->flags)) {
            Shape::markObjectAsPrototype(rtArena(), reinterpret_cast<ObjectHeader*>(protoHdr));
        }
        FunctionHeader* live = fnVal.get().asObject<FunctionHeader>();
        const bool shareUserRoot = live->native_base == 0 && !live->prototype_readonly;
        live->instance_shape = shareUserRoot
                                   ? rtInstanceRootShapeForPrototype(proto.get(), rtInstanceInlineSlots(live))
                                   : rtNewProgramRootShape(proto.get(), rtInstanceInlineSlots(live));
        return;
    }

    // A generator function's is an object of its kind's prototype, with no
    // `constructor` (15.5.4 step 5, 15.6.4 step 5).
    const bool generator = fn->isGeneratorFunction();
    Rooted<Value> parent{!generator ? rtObjectPrototype()
                                    : rtIteratorPrototype(fn->isAsyncFunction() ? IteratorProto::AsyncGenerator
                                                                                : IteratorProto::Generator)};
    fn = fnVal.get().asObject<FunctionHeader>();
    Shape* protoShape = rtNewProgramRootShape(parent.get(), rtPrototypeInlineSlots(fn));
    protoShape->used_as_prototype = true;
    ObjectHeader* proto = ObjectHeader::create(rtHeap(), rtArena(), protoShape);
    proto->header.flags = HeapKind::Plain;

    fn = fnVal.get().asObject<FunctionHeader>();  // create() may have moved it
    fn->prototype = Value::fromObject(proto);
    fn->instance_shape = rtInstanceRootShapeForPrototype(fn->prototype, rtInstanceInlineSlots(fn));
    if (!generator) rtInstallPrototypeConstructor(fnVal);
    rtShapeCellsNoteShape(fnVal.get().asObject<FunctionHeader>()->instance_shape);
    if (generator) rtLinkFirstGenerator(fnVal);
}

void rtEnsureFunctionProperties(Rooted<Value>& fnVal) {
    FunctionHeader* fn = fnVal.get().asObject<FunctionHeader>();
    // A function lockdown hardened while it had no statics (fn.h,
    // harden_on_write) is frozen now, so whatever asked in order to write finds
    // what lockdown would have left.
    if (fn->harden_on_write) {
        fn->harden_on_write = false;
        rtHardenNow(fnVal.get());
    }
}

// ECMA-262 6.1.7.1 OwnPropertyKeys, in one place because six callers need the
// same answer and a second copy of the integer-first split would be a second
// chance to get `"10"` before `"2"` wrong. Enumerable-only by default because
// most callers — `Object.keys`, object spread, object rest and `for-in` — are
// defined over own enumerable keys, and a class method is not one.
//
// The three groups are the specification's, and the ORDER between them is
// pinned rather than incidental: integer-like keys ascending, then the
// remaining string keys in creation order, then the symbol keys in creation
// order. Symbols last is a rule about the answer and not about how they are
// stored — a symbol-keyed property sits in the transition chain wherever it was
// added, and this is where 6.1.7.1's grouping is applied. Nothing here consults
// a hash table, so the order is a function of the program and not of an address.
PropertyKeyList rtOwnKeysOrdered(const ObjectHeader* obj, bool enumerableOnly) {
    // A String exotic object's own keys begin with the index properties
    // 10.4.3.4 synthesised from the wrapped characters, and bronze answers
    // those on the property path only. Minting a key for one here would have to
    // allocate — an arena key is interned from a heap string — in the middle of
    // a walk whose whole contract is that it does not, and this function is
    // handed a RAW header that an allocation would move. So it is refused by
    // name; reporting a String object as having no indices is the wrong answer
    // rather than the missing one.
    rtCheckStringExoticOwnKeys(Value::fromObject(obj), "enumerating");
    // The lists root their keys (key_list.h), so collecting them up front is
    // safe across whatever the caller allocates — or runs — while walking
    // them. The sorting vectors below live only until nothing has allocated.
    Shape* shape = obj->shape;
    PropertyKeyList inserted =
        shape ? shape->ownKeysInInsertionOrder(enumerableOnly) : PropertyKeyList{};

    std::vector<std::pair<uint32_t, PropertyKey>> intKeys;
    std::vector<PropertyKey> strKeys;
    std::vector<PropertyKey> symKeys;
    for (PropertyKey k : inserted) {
        if (k.isSymbol()) {
            symKeys.push_back(k);
            continue;
        }
        uint32_t idx = 0;
        StringHeader* s = k.string();
        if (s->isLatin1() && rtIsIntegerLikeKey(latin1View(s), idx)) {
            intKeys.emplace_back(idx, k);
        } else {
            strKeys.push_back(k);
        }
    }
    std::sort(intKeys.begin(), intKeys.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    PropertyKeyList ordered;
    ordered.reserve(intKeys.size() + strKeys.size() + symKeys.size());
    for (const auto& [idx, name] : intKeys) ordered.push_back(name);
    for (PropertyKey name : strKeys) ordered.push_back(name);
    for (PropertyKey name : symKeys) ordered.push_back(name);
    return ordered;
}

StringKeyList rtOwnStringKeysOrdered(const ObjectHeader* obj, bool enumerableOnly) {
    StringKeyList names;
    for (PropertyKey k : rtOwnKeysOrdered(obj, enumerableOnly)) {
        // Symbols are last, so this could stop at the first one — it does not,
        // because "the order happens to make the loop right" is how an
        // ordering change becomes a silently missing key.
        if (StringHeader* s = k.string()) names.push_back(s);
    }
    return names;
}

namespace {
struct ShapeKeyList {
    const Shape* shape = nullptr;
    std::vector<StringHeader*> keys;
};
constexpr size_t kShapeKeyLists = 256;
// Raw pointer freed by rtForgetShapeKeyLists() during rtTeardownThreadState():
// a non-trivial thread_local here registers its destructor after rt_state.cpp's
// teardown guard and runs first at thread exit (LIFO), freeing the slot vectors
// before rtTeardownThreadState() clears them.
thread_local std::array<ShapeKeyList, kShapeKeyLists>* t_shapeKeyLists = nullptr;
}  // namespace

const std::vector<StringHeader*>* rtShapeEnumerableStringKeys(const Shape* shape) {
    if (shape == nullptr || shape->isDictionary()) return nullptr;
    if (!t_shapeKeyLists) t_shapeKeyLists = new std::array<ShapeKeyList, kShapeKeyLists>();
    ShapeKeyList& slot =
        (*t_shapeKeyLists)[(reinterpret_cast<uintptr_t>(shape) >> 4) % kShapeKeyLists];
    if (slot.shape == shape) return &slot.keys;
    // Insertion order with the integer-like names first, ascending (10.1.11):
    // rtOwnKeysOrdered's order, for a shape instead of an object.
    std::vector<std::pair<uint32_t, StringHeader*>> intKeys;
    std::vector<StringHeader*> strKeys;
    for (const Shape* n = shape; n != nullptr; n = n->parent) {
        if (!n->key.valid() || !n->enumerable) continue;
        StringHeader* name = n->key.string();
        if (name == nullptr) continue;
        uint32_t idx = 0;
        if (name->isLatin1() && rtIsIntegerLikeKey(latin1View(name), idx)) {
            intKeys.emplace_back(idx, name);
        } else {
            strKeys.push_back(name);
        }
    }
    std::sort(intKeys.begin(), intKeys.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    slot.shape = shape;
    slot.keys.clear();
    for (const auto& [idx, name] : intKeys) slot.keys.push_back(name);
    // The chain was walked newest first.
    slot.keys.insert(slot.keys.end(), strKeys.rbegin(), strKeys.rend());
    return &slot.keys;
}

void rtForgetShapeKeyLists() noexcept {
    delete t_shapeKeyLists;
    t_shapeKeyLists = nullptr;
}

namespace {

// 13.3.7.2 GetSuperConstructor: the ACTIVE FUNCTION's [[Prototype]], which
// compiled code reads before the arguments (il_op.h super.base). That is the
// heritage `class.extend` linked (fn->parent), or whatever a program put there
// since with `Object.setPrototypeOf` — never the heritage expression evaluated
// again. A function that was never linked has undefined there, and
// %Function.prototype%, which is no constructor: `class extends null`
// constructs through here.
Value superConstructorOf(uint64_t baseBits) {
    const Value base(baseBits);
    return base.isUndefined() ? rtFunctionPrototypeObject() : base;
}

uint64_t throwSuperNotConstructor(Value base) {
    return rtThrowTypeError("Super constructor " +
                            std::string(base.isNull() ? "null" : valueKindName(base)) +
                            " is not a constructor")
        .rawBits();
}

// A builtin base run on the receiver a construction allocated: the receiver it
// filled, or the object it built of its own, on the receiver's prototype
// (native_base.h).
Value constructNativeOn(Rooted<Value>& base, Rooted<Value>& self, uint32_t argc, const uint64_t* argv) {
    // 20.4.1.1 step 1, 21.2.1.1 step 1: these two are called, never constructed.
    if (rtIsSymbolConstructor(base.get()) || rtIsBigIntConstructor(base.get())) {
        return rtThrowTypeError(std::string(rtIsSymbolConstructor(base.get()) ? "Symbol" : "BigInt") +
                                " is not a constructor");
    }
    Value result = Value::fromUndefined();
    if (!rtConstructValueBuiltin(base.get(), argc, argv, result)) {
        result = base.get().asObject<FunctionHeader>()->call(
            self.get(), argc, const_cast<Value*>(reinterpret_cast<const Value*>(argv)));
    }
    if (!result.isObject()) return self.get();
    Rooted<Value> made{result};
    rtAdoptReceiverPrototype(base, self, made);
    return made.get();
}

// 13.3.7.1 step 6, Construct(base, args, NewTarget), on the receiver this
// constructor already allocated: a proxy's `construct` trap (whose object
// replaces the receiver), a bound function's target with the bound arguments
// first (10.4.1.2; [[BoundThis]] is ignored), or the base function run on the
// receiver. The value is the receiver from here on (step 7, BindThisValue):
// the OBJECT the base returned when it returned one — a base constructor may
// hand back something other than the instance it was given, and
// `customElements.define` upgrading an element obtained earlier is exactly
// that — and the receiver it was given otherwise. `argv` is the caller's
// rooted block (or an array's elements, read before anything allocates).
uint64_t superConstruct(Rooted<Value>& base, Rooted<Value>& self, uint32_t argc, const uint64_t* argv) {
    // A bound function's constructibility is its target's (10.4.1.2), so it
    // is unwrapped before the test.
    if (Value target, boundThis, boundArgs; rtBoundFunctionState(base.get(), target, boundThis, boundArgs)) {
        (void)boundThis;
        Rooted<Value> targetRoot{target};
        Rooted<Value> argsRoot{boundArgs};
        const uint32_t bound = argsRoot.get().asObject<EnvHeader>()->slotCount() - 2;
        RootedBlock block(bound + argc);
        const HeapValue* boundSlots = argsRoot.get().asObject<EnvHeader>()->slotsData();
        for (uint32_t i = 0; i < bound; ++i) block.set(i, boundSlots[2 + i]);
        for (uint32_t i = 0; i < argc; ++i) block.set(bound + i, Value(argv[i]));
        return superConstruct(targetRoot, self, bound + argc, block.data());
    }
    if (!rtIsConstructorValue(base.get())) return throwSuperNotConstructor(base.get());
    if (base.get().asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        return rtProxyConstruct(base.get(), argc, argv, NewTargetScope::current());
    }
    auto* fn = base.get().asObject<FunctionHeader>();
    if (!fn->isNativeCode()) {
        const Value result = fn->call(self.get(), argc, const_cast<Value*>(reinterpret_cast<const Value*>(argv)));
        return result.isObject() ? result.rawBits() : self.get().rawBits();
    }
    return constructNativeOn(base, self, argc, argv).rawBits();
}

}  // namespace

extern "C" {

uint64_t bronze_create_object() {
    recordHelperCall("bronze_create_object");
    ObjectHeader* obj = ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShape());
    obj->header.flags = HeapKind::Plain;
    return Value::fromObject(obj).rawBits();
}

// A literal the compiler predicted `inlineSlots` own properties for: an empty
// object on Object.prototype's root of that capacity (rt_state.h
// rtPlainObjectShapeSized), which also publishes the root into the TLS block
// for the inline path's next allocation.
uint64_t bronze_create_object_sized(uint32_t inlineSlots) {
    recordHelperCall("bronze_create_object");
    ObjectHeader* obj = ObjectHeader::create(rtHeap(), rtArena(), rtPlainObjectShapeSized(inlineSlots));
    obj->header.flags = HeapKind::Plain;
    return Value::fromObject(obj).rawBits();
}

// The tagged allocator's miss (bronze_abi_functions.h): every bronze object
// generated code allocates is a cell, so `header` only says what the inline
// window writes for it.
uint64_t bronze_gc_alloc(uint64_t bytes, uint64_t header) {
    (void)header;
    HeapObjectHeader* h = rtHeap().allocate(static_cast<size_t>(bytes) - sizeof(HeapObjectHeader), Tag::Object,
                                            GcLayout::Cell);
    return Value::fromObject(reinterpret_cast<ObjectHeader*>(h)).rawBits();
}

uint64_t bronze_create_array(uint32_t length) {
    recordHelperCall("bronze_create_array");
    // The floor is ABI: generated code's inline literal (il_alloc_lowering.cpp)
    // allocates the same capacity, so an array is the same object whichever
    // path made it.
    uint32_t cap = (length < BRONZE_ABI_ARRAY_MIN_CAPACITY) ? BRONZE_ABI_ARRAY_MIN_CAPACITY : length;
    ArrayHeader* arr = ArrayHeader::create(rtHeap(), cap);
    arr->length = length;
    if (length == 0) {
        arr->reserved |= ArrayHeader::kElementsAreNumbers;
        arr->syncElementsKind();
    }
    return Value::fromObject(arr).rawBits();
}

uint64_t bronze_create_function(bronze_fn_code code, uint32_t arity, uint32_t length,
                                uint32_t nameKey, uint32_t fnFlags, uint64_t envBits) {
    recordHelperCall("bronze_create_function");
    FunctionHeader* fn =
        FunctionHeader::createCompiled(rtHeap(), code, arity, length, nameKey, fnFlags, envBits);
    return Value::fromObject(fn).rawBits();
}

// `class D extends B` — the two prototype links a class sets up, and the only
// runtime concept classes add. Instances: D.prototype's proto is B.prototype,
// so an inherited method is found by the ordinary chain walk. Statics: D's
// shape is rooted at B (fn.h), so `D.staticOfB()` resolves the same way.
//
// D.prototype is REPLACED rather than mutated, because the prototype lives on
// the shape — which is also why this must run before any method is stored on
// it.
void bronze_class_extends(uint64_t derivedBits, uint64_t baseBits) {
    Value derivedVal(derivedBits);
    Value baseVal(baseBits);
    if (!derivedVal.isObject() ||
        derivedVal.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        fatal("internal: class extends with a non-function derived class");
    }
    Rooted<Value> derived{derivedVal};
    Rooted<Value> base{baseVal};
    // 15.7.14 step 8.b: `extends null`. The instances' chain ends at the
    // derived prototype, and the constructor keeps %Function.prototype% as its
    // [[Prototype]] (fn->parent stays empty), which is no constructor: a
    // `super()` in it throws, and a constructor that returns an object of its
    // own is the way to build one.
    if (baseVal.isNull()) {
        ObjectHeader* proto = ObjectHeader::create(
            rtHeap(), rtArena(),
            rtNewProgramRootShape(Value::fromNull(), rtPrototypeInlineSlots(derived.get().asObject<FunctionHeader>())));
        proto->header.flags = HeapKind::Plain;
        Rooted<Value> protoRoot{Value::fromObject(proto)};
        FunctionHeader* fn = derived.get().asObject<FunctionHeader>();
        fn->prototype = protoRoot.get();
        fn->instance_shape = rtInstanceRootShapeForPrototype(protoRoot.get(), rtInstanceInlineSlots(fn));
        rtInstallPrototypeConstructor(derived);
        rtShapeCellsNoteShape(derived.get().asObject<FunctionHeader>()->instance_shape);
        return;
    }
    // Step 8.e: anything else must be a constructor — an arrow, a method, an
    // async function, a non-constructor builtin and every primitive are
    // refused here, at the definition.
    if (!rtIsConstructorValue(baseVal)) {
        rtThrowTypeError("Class extends value " +
                         std::string(baseVal.isUndefined() ? "undefined" : valueKindName(baseVal)) +
                         " is not a constructor or null");
        return;
    }
    if (baseVal.isObject() && baseVal.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        // 15.7.14 ClassDefinitionEvaluation over a PROXY superclass: step 8.e
        // (IsConstructor, above: a proxy has [[Construct]] exactly when its
        // target has, 10.5.13) holds, and step 8.g reads `Get(superclass,
        // "prototype")` — through the proxy's [[Get]], so a `get` trap sees
        // it — which must be an object or null (8.h). The statics chain links
        // to the proxy ITSELF (step 6: it is the derived constructor's
        // [[Prototype]]), so an inherited static resolves through its traps;
        // none of the function-specific realization below applies, because
        // the proxy has no prototype slot or statics of its own.
        Rooted<Value> key{rtMakeString("prototype")};
        Rooted<Value> protoParent{rtProxyGet(base.get(), key.get(), base.get())};
        if (!protoParent.get().isObject() && !protoParent.get().isNull()) {
            rtThrowTypeError("Class extends value does not have valid prototype property");
            return;
        }
        ObjectHeader* proto = ObjectHeader::create(
            rtHeap(), rtArena(),
            rtNewProgramRootShape(protoParent.get(), rtPrototypeInlineSlots(derived.get().asObject<FunctionHeader>())));
        proto->header.flags = HeapKind::Plain;
        Rooted<Value> protoRoot{Value::fromObject(proto)};
        Shape* staticsRoot = rtBareRootShapeForPrototype(base.get());
        FunctionHeader* fn = derived.get().asObject<FunctionHeader>();
        fn->prototype = protoRoot.get();
        fn->shape = staticsRoot;
        fn->instance_shape = rtInstanceRootShapeForPrototype(protoRoot.get(), rtInstanceInlineSlots(fn));
        fn->parent = base.get();
        rtInstallPrototypeConstructor(derived);
        rtShapeCellsNoteShape(derived.get().asObject<FunctionHeader>()->instance_shape);
        return;
    }
    // Step 8.g-8.h: Get(superclass, "prototype"), an object or null. A bound
    // function is a constructor with no `prototype` of its own, and its
    // undefined is refused here like a primitive is.
    {
        Rooted<Value> key{rtMakeString("prototype")};
        const Value protoParent = rtGetWithReceiver(base, key, base);
        if (!protoParent.isObject() && !protoParent.isNull()) {
            rtThrowTypeError("Class extends value does not have valid prototype property");
            return;
        }
    }
    // `extends Proxy`, whose constructor has no `prototype` in the language.
    rtCheckNativeBaseExtends(base);
    rtEnsureFunctionPrototype(base);
    rtEnsureFunctionProperties(base);
    // 15.7.14 step 6 makes the base constructor the derived one's
    // [[Prototype]], and the statics chain built below IS that link — so a
    // base whose statics are answered beside the value has to write them into
    // its own statics first, or `MyArr.of` is a silent `undefined`. Nothing to
    // do for an ordinary class, and nothing to do twice (runtime/native_base.h).
    rtRealizeNativeStatics(base);
    // Which exotic object `new Derived()` must allocate, recorded on the
    // derived constructor rather than rediscovered by walking the chain at
    // every construction. Inherited THROUGH a user class, so `class C extends
    // MyMap` allocates a Map exactly as `class MyMap extends Map` does.
    rtInheritNativeBase(derived, base);

    // A base whose `prototype` slot is EMPTY gives the subclass nothing above
    // it to link to, and its chain ends at NULL. Spelling it `undefined` —
    // which is what an empty base slot used to produce — made the chain
    // unwalkable instead of finite. Every intrinsic constructor writes its
    // prototype object into the slot when it is built and the ordinary ones
    // just had theirs ensured, so this is the finite answer for a base a
    // program emptied by hand (`F.prototype = 1` in sloppy code).
    Rooted<Value> baseProto{base.get().asObject<FunctionHeader>()->prototype};
    if (!baseProto.get().isObject()) baseProto.set(Value::fromNull());
    ObjectHeader* proto = ObjectHeader::create(
        rtHeap(), rtArena(),
        rtNewProgramRootShape(baseProto.get(), rtPrototypeInlineSlots(derived.get().asObject<FunctionHeader>())));
    proto->header.flags = HeapKind::Plain;
    Rooted<Value> protoRoot{Value::fromObject(proto)};

    // D's statics inherit through B itself: a bare root over the base
    // constructor (fn.h), arena-only, so nothing here moves.
    Shape* staticsRoot = rtBareRootShapeForPrototype(base.get());

    FunctionHeader* fn = derived.get().asObject<FunctionHeader>();
    fn->prototype = protoRoot.get();
    fn->shape = staticsRoot;
    // After rtInheritNativeBase above: a class reaching a native base
    // allocates exotic objects, which keep the default inline slots.
    fn->instance_shape = (fn->native_base == 0)
                             ? rtInstanceRootShapeForPrototype(protoRoot.get(), rtInstanceInlineSlots(fn))
                             : rtNewProgramRootShape(protoRoot.get(), rtInstanceInlineSlots(fn));
    // 15.7.14 step 6: the derived constructor's own [[Prototype]] IS the base
    // constructor. The statics root above is what makes an inherited static
    // RESOLVE; this is what makes `Object.getPrototypeOf(D)` say so, and the
    // two are separate facts — a program can read the link without ever
    // touching a static.
    fn->parent = base.get();
    // The replacement prototype needs its own back-pointer, or `D.prototype`
    // would inherit the BASE's and `new this.constructor()` on a derived
    // instance would build a base instance.
    rtInstallPrototypeConstructor(derived);
    rtShapeCellsNoteShape(derived.get().asObject<FunctionHeader>()->instance_shape);
}

uint64_t bronze_construct(uint64_t fnBits, uint32_t argc, const uint64_t* argvBits) {
    recordCallSite("bronze_construct", fnBits);
    Value fnVal(fnBits);
    // 10.5.13: a Proxy has [[Construct]] exactly when its target had one, and
    // the operation is the `construct` trap or the forwarded construction —
    // never the ordinary path below, which would read a ProxyHeader as a
    // FunctionHeader.
    if (fnVal.isObject() && fnVal.asObject<HeapObjectHeader>()->flags == ProxyHeader::kFlags) {
        // 13.3.5.1.1 step 6: `new p()` constructs with newTarget = p.
        return rtProxyConstruct(fnVal, argc, argvBits, fnVal);
    }
    if (!fnVal.isObject() || fnVal.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
        return rtThrowNotConstructor(fnVal).rawBits();
    }
    // A compiled function this helper already took the plain path for (the
    // vet byte, below): every probe between here and there answers by facts
    // that never change for it — a bound function, a wrapper, `BigInt`, the
    // RegExp and Array intrinsics are all natives; [[Construct]] is its flag
    // byte; its native base was recorded when its class was defined — so it
    // goes straight to the allocation and the call. A derived class whose
    // `super()` the runtime may run (its body reads the new.target scope)
    // comes here on every `new`.
    if (const FunctionHeader* vetted = fnVal.asObject<FunctionHeader>();
        vetted->construct_vetted && !vetted->isNativeCode()) {
        NewTargetScope targetScope(fnVal);
        Rooted<Value> fnRoot{fnVal};
        ObjectHeader* instance = ObjectHeader::create(rtHeap(), rtArena(), vetted->instance_shape);
        instance->header.flags = HeapKind::Plain;
        Rooted<Value> self{Value::fromObject(instance)};
        const Value result = fnRoot.get().asObject<FunctionHeader>()->call(
            self.get(), argc, const_cast<Value*>(reinterpret_cast<const Value*>(argvBits)));
        return result.isObject() ? result.rawBits() : self.get().rawBits();
    }
    // `new Array()` and `new Array(n)` on the intrinsic itself: the instance
    // the protocol below would allocate (NewTarget's own, so the same
    // allocation) and the length write arrayConstructor would make on it,
    // without the scopes and the call between them. A length it would refuse,
    // or a long one, takes the constructor and gets its answer.
    constexpr double kDirectArrayLength = 4096.0;
    if (argc <= 1 && rtIsArrayConstructor(fnVal)) {
        const Value lenArg = argc == 1 ? Value(argvBits[0]) : Value::fromDouble(0.0);
        if (lenArg.isNumber()) {
            const double len = lenArg.asNumber();
            if (len >= 0.0 && len <= kDirectArrayLength && std::floor(len) == len) {
                const auto n = static_cast<uint32_t>(len);
                ArrayHeader* arr = ArrayHeader::create(rtHeap(), n);
                arr->length = n;
                return Value::fromObject(arr).rawBits();
            }
        }
    }
    if (uint64_t fastColl; rtTryFastConstructCollection(fnVal, argc, argvBits, fastColl)) {
        return fastColl;
    }
    NewTargetScope targetScope(fnVal);

    // A BOUND function constructs its TARGET (10.4.1.2): the bound arguments
    // are prepended, [[BoundThis]] is IGNORED — `new` supplies the receiver —
    // and the instance's prototype is the target's, which is why this unwraps
    // BEFORE the ordinary path below could materialise a prototype on the
    // bound function itself. One layer per recursion, so `f.bind(a).bind(b)`
    // flattens through the chain exactly as 10.4.1.2's delegation does.
    if (Value target, boundThis, boundArgs;
        rtBoundFunctionState(fnVal, target, boundThis, boundArgs)) {
        (void)boundThis;
        Rooted<Value> targetRoot{target};
        Rooted<Value> argsRoot{boundArgs};
        const uint32_t bound = argsRoot.get().asObject<EnvHeader>()->slotCount() - 2;
        // The combined block is a RootedBlock because the recursion allocates
        // before it reads its block — the exact contract the comment further
        // down names, satisfied the way bronze_construct_spread satisfies it.
        RootedBlock block(bound + argc);
        const HeapValue* boundSlots = argsRoot.get().asObject<EnvHeader>()->slotsData();
        for (uint32_t i = 0; i < bound; ++i) block.set(i, boundSlots[2 + i]);
        for (uint32_t i = 0; i < argc; ++i) block.set(bound + i, Value(argvBits[i]));
        return bronze_construct(targetRoot.get().rawBits(), bound + argc, block.data());
    }

    // `new String(x)` and `new Boolean(x)` build the wrapper INSTEAD of the
    // ordinary instance, and cannot be left to run their bodies below: a native
    // constructor cannot see NewTarget through the uniform calling convention,
    // so its body returns the primitive, and the rule at the foot of this
    // function discards any non-object return in favour of the plain instance.
    // The program would receive `{}` — `new String("ab").length` read
    // `undefined` — which is why this was a named refusal before there was an
    // exotic object to hand back.
    if (Value wrapper; rtConstructPrimitiveWrapper(fnVal, argc, argvBits, wrapper)) {
        return wrapper.rawBits();
    }

    // 21.2.1.1 step 1: `new BigInt(x)` is a TypeError. For the same reason the
    // wrappers above are intercepted — the body returns a primitive and the
    // rule at the foot of this function would discard it in favour of an empty
    // instance — except that here the language's answer is the throw itself.
    if (rtIsBigIntConstructor(fnVal)) {
        return rtThrowTypeError("BigInt is not a constructor").rawBits();
    }
    // 28.2.1.1: no receiver is allocated for it, a proxy having no prototype
    // of its own.
    if (rtIsProxyConstructor(fnVal)) return rtConstructProxy(argc, argvBits);
    // 20.4.1.1 step 1, the same of `new Symbol()`.
    if (rtIsSymbolConstructor(fnVal)) return rtThrowTypeError("Symbol is not a constructor").rawBits();

    // 10.2.2: an arrow, a method, an accessor, a generator and an async
    // function have no [[Construct]] at all, so `new` on one is a TypeError
    // rather than an instance. Asked HERE and not at the top of the function
    // because the three interceptions above it — a bound function, a primitive
    // wrapper, `BigInt` — each construct something this object's own flags
    // could not describe, and a bound function's constructibility is its
    // TARGET's (10.4.1.2), which the recursion has already reduced to.
    if (const FunctionHeader* nonCtor = fnVal.asObject<FunctionHeader>();
        !nonCtor->hasConstruct()) {
        // The form, named, because "is not a constructor" about a thing the
        // program plainly wrote as a function is the diagnostic that sends a
        // reader looking for a typo. Which form it is comes off the same byte
        // the refusal does.
        const char* form = nonCtor->isGeneratorFunction() && nonCtor->isAsyncFunction()
                               ? "an async generator function"
                           : nonCtor->isGeneratorFunction() ? "a generator function"
                           : nonCtor->isAsyncFunction()     ? "an async function"
                           : nonCtor->isNativeCode()        ? "a builtin function"
                                                            : "an arrow function or a method";
        std::string named =
            nonCtor->name ? ("`" + rtUtf8Chars(nonCtor->name) + "`") : std::string("this value");
        return rtThrowTypeError(named + " is not a constructor (" + form +
                                " has no [[Construct]] — ECMA-262 10.2.2)")
            .rawBits();
    }

    Rooted<Value> fnRoot{fnVal};

    // A constructor whose instances are a NATIVE EXOTIC OBJECT — `Map` itself,
    // and every class that reaches it through `extends`. `fnRoot` IS NewTarget
    // here, so this one site is 10.1.13 OrdinaryCreateFromConstructor: the
    // exotic object is allocated with the prototype 10.1.14 takes from
    // NewTarget, the derived constructor receives it as `this`, and `super()`
    // — the base's body run on that receiver — initializes it in place.
    //
    // It returns BEFORE `construct_vetted` is set, and that is load-bearing
    // rather than incidental: the inline `new` fast path in generated code
    // bump-allocates a plain object and can express nothing else, so leaving
    // the byte clear for these functions is what keeps the fast path from ever
    // producing a slotless instance behind this helper's back.
    if (const uint8_t nativeBase = rtNativeBaseOf(fnRoot.get());
        nativeBase != NativeBase::None) {
        Rooted<Value> self{rtAllocateNativeBaseInstance(nativeBase, fnRoot)};
        // The scope is what lets the BASE body — reached through however many
        // `super()` hops — tell the object it was handed to fill from a
        // receiver a program passed to `Map.call(...)`. Pushed BEFORE the
        // header is derived, so nothing it does can leave `live` stale.
        NativeReceiverScope receiverScope(self.get());
        FunctionHeader* live = fnRoot.get().asObject<FunctionHeader>();
        Value result = live->call(self.get(), argc,
                                  const_cast<Value*>(reinterpret_cast<const Value*>(argvBits)));
        return result.isObject() ? result.rawBits() : self.get().rawBits();
    }

    rtEnsureFunctionPrototype(fnRoot);

    FunctionHeader* fn = fnRoot.get().asObject<FunctionHeader>();
    Shape* instanceShape = fn->instance_shape;
    if (instanceShape != nullptr) {
        // The vet byte for the inline `new` fast path (bronze_abi.h): reaching
        // this line IS the fact the byte records — the bound and wrapper probes
        // above both missed, and the prototype/instance_shape pair now exists.
        // Both probes answer by the code pointer, which never changes, so the
        // byte can never go stale; this is the only line that sets it.
        fn->construct_vetted = true;
    } else {
        // ECMA-262 10.1.13 OrdinaryCreateFromConstructor: a non-object
        // `.prototype` falls back to %Object.prototype% without vetting inline
        // construction on null `instance_shape`.
        instanceShape = rtNewProgramRootShape(rtObjectPrototype(), rtInstanceInlineSlots(fn));
    }
    ObjectHeader* instance = ObjectHeader::create(rtHeap(), rtArena(), instanceShape);
    instance->header.flags = HeapKind::Plain;

    Rooted<Value> self{Value::fromObject(instance)};
    // This helper is the one place in the runtime that ALLOCATES before it
    // reads its argument block — `rtEnsureFunctionPrototype` and the instance
    // above — so the block must already be rooted when it arrives, and "argv
    // points into the caller's frame" is not the reason, and on its own it
    // would not be enough. Two callers, and each satisfies it its own way:
    // generated code puts the block in its GC root frame, and
    // `bronze_construct_spread` builds a `RootedBlock`. A third caller has to
    // do one or the other.
    fn = fnRoot.get().asObject<FunctionHeader>();
    Value result = fn->call(self.get(), argc,
                            const_cast<Value*>(reinterpret_cast<const Value*>(argvBits)));

    // JS: a constructor returning an object replaces the instance; any other
    // return value (including undefined) is ignored.
    return result.isObject() ? result.rawBits() : self.get().rawBits();
}

// `create.this f` (il_op.h) off the inline path: generated code reaches this
// only behind the construction test of `f`, a function object the plain path
// above vetted, so the instance is that path's own allocation.
uint64_t bronze_create_this(uint64_t fnBits) {
    recordHelperCall("bronze_create_this");
    Rooted<Value> fnRoot{Value(fnBits)};
    ObjectHeader* instance =
        ObjectHeader::create(rtHeap(), rtArena(), fnRoot.get().asObject<FunctionHeader>()->instance_shape);
    instance->header.flags = HeapKind::Plain;
    return Value::fromObject(instance).rawBits();
}

uint64_t bronze_vet_construct(uint64_t fnBits) {
    const Value fnVal(fnBits);
    if (!fnVal.isObject() || fnVal.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return 0;
    FunctionHeader* fn = fnVal.asObject<FunctionHeader>();
    if (fn->realmSlot() != rtCurrentRealmSlot()) return 0;
    if (fn->construct_vetted && fn->instance_shape != nullptr) return 1;
    if (fn->isNativeCode() || !fn->hasConstruct()) return 0;
    if (Value t, bThis, bArgs; rtBoundFunctionState(fnVal, t, bThis, bArgs)) return 0;
    if (rtNativeBaseOf(fnVal) != NativeBase::None) return 0;
    if (!fn->prototype.isUndefined() && !fn->prototype.isObject()) return 0;
    if (fn->prototype_assigned && !fn->prototype.isObject()) return 0;
    Rooted<Value> fnRoot{fnVal};
    rtEnsureFunctionPrototype(fnRoot);
    FunctionHeader* live = fnRoot.get().asObject<FunctionHeader>();
    if (live->instance_shape == nullptr) return 0;
    live->construct_vetted = true;
    rtShapeCellsWarmPendingChildren(live->instance_shape);
    return 1;
}

// A record's size as the backend lays the records out (codegen-brass il_abi.h
// kPretenureSiteBytes).
static_assert(sizeof(brass::gc::PretenureSite) == 16, "a pretenured site's record, sized twice");

uint64_t bronze_alloc_pretenured(uint64_t shapeBits, uint64_t siteBits) {
    auto* shape = reinterpret_cast<Shape*>(static_cast<uintptr_t>(shapeBits));
    // The header word the inline bump writes: Tag::Object, HeapKind::Plain
    // and the object's bronze size, which also sizes it.
    const uint64_t header = shape->bare_header;
    const size_t total = static_cast<size_t>(header >> 32);
    if (total == 0) return 0;
    auto* site = reinterpret_cast<brass::gc::PretenureSite*>(static_cast<uintptr_t>(siteBits));
    HeapObjectHeader* raw = rtHeap().tryAllocatePretenured(total - sizeof(HeapObjectHeader), Tag::Object, *site);
    if (raw == nullptr) return 0;
    // The shape, then the overflow word and the inline slots, undefined (no
    // reference, so raw stores: no barrier to run).
    auto* words = reinterpret_cast<uint64_t*>(raw);
    words[0] = header;
    words[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(shape));
    for (size_t i = 2; i < total / sizeof(uint64_t); ++i) words[i] = Value::fromUndefined().rawBits();
    if (shape->root) gcShadeEdge(shape->root->prototypeValue());
    return Value::fromObject(reinterpret_cast<ObjectHeader*>(raw)).rawBits();
}

uint64_t bronze_dynamic_call(uint64_t calleeBits, uint64_t thisBits, uint32_t argc,
                             const uint64_t* argvBits) {
    recordCallSite("bronze_dynamic_call", calleeBits);
    recordDynamicCallMiss(calleeBits, thisBits, argc, argvBits);
    // A builtin that calls a builtin (an array's join of the arrays in it, a
    // bound function of a bound function) has no prologue to ask.
    rtCheckNativeStack();
    Value calleeVal(calleeBits);
    // A runtime builtin called through a reference (`const sqrt = Math.sqrt;
    // sqrt(x)`, a callback a builtin was handed): C++ that needs neither the
    // generated-code entry nor, when it reads no new.target
    // (rtEntersWithoutScope), the scope below, so it is called as the function
    // it is — only its realm is entered first. The entry and the scope were
    // two thirds of such a call. Fewer arguments than its arity, a class
    // constructor and every non-native take the general path.
    if (calleeVal.isObject() && calleeVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        auto* fn = calleeVal.asObject<FunctionHeader>();
        if (!(fn->function_flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) &&
            (fn->arity == 0 || argc >= fn->arity) && rtEntersWithoutScope(fn)) {
            CalleeRealmScope realm(fn->realmSlot());
            if (realm.dead()) return rtThrowTypeError(kDeadRealmCall).rawBits();
            if (!fn->isNativeCode() || rtIsSelfHostedCode(reinterpret_cast<const void*>(fn->code))) {
                return rtEnterJs(fn->code, fn->env_record.rawBits(), thisBits, argc, argvBits);
            }
            return fn->code(fn->env_record.rawBits(), thisBits, argc, argvBits);
        }
    }
    NewTargetScope targetScope(Value::fromUndefined());
    if (!calleeVal.isObject()) {
        return rtThrowTypeError(std::string(valueKindName(calleeVal)) + " is not a function")
            .rawBits();
    }
    auto* hdr = calleeVal.asObject<HeapObjectHeader>();
    // 10.5.12 [[Call]]: the `apply` trap, or the forwarded call. Before the
    // function check below, because a callable proxy is not a function object
    // and `typeof` already reports it as one.
    if (hdr->flags == ProxyHeader::kFlags) {
        return rtProxyCall(calleeVal, Value(thisBits), argc, argvBits);
    }
    if (hdr->flags != HeapKind::Function) {
        return rtThrowTypeError(std::string(valueKindName(calleeVal)) + " is not a function")
            .rawBits();
    }
    auto* fn = reinterpret_cast<FunctionHeader*>(hdr);
    // 10.2.1 [[Call]] step 2: a class constructor has [[Call]], and it throws.
    // `new` reaches the same code through bronze_construct, never here.
    if (fn->function_flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) {
        return rtThrowTypeError("Class constructor " +
                                (fn->name ? rtUtf8Chars(fn->name) : std::string()) +
                                " cannot be invoked without 'new'")
            .rawBits();
    }
    // The callee runs in its own realm (realm.h, CalleeRealmScope).
    CalleeRealmScope realm(fn->realmSlot());
    if (realm.dead()) return rtThrowTypeError(kDeadRealmCall).rawBits();
    if (fn->arity == 0 || argc >= fn->arity) {
        return rtEnterJs(fn->code, fn->env_record.rawBits(), thisBits, argc, argvBits);
    }
    // argvBits already points into the caller's GC root frame, so it is rooted
    // exactly as long as the call needs it — copying it into a vector would
    // build an *unrooted* duplicate and cost a malloc per call.
    Value* argv = reinterpret_cast<Value*>(const_cast<uint64_t*>(argvBits));
    return fn->call(Value(thisBits), argc, argv).rawBits();
}

uint64_t bronze_get_new_target() {
    recordHelperCall("bronze_get_new_target");
    return NewTargetScope::current().rawBits();
}

// `super(...)`. Lowering stores the result into the derived constructor's
// `this` binding, so what leaves here is the whole of the rebinding.
uint64_t bronze_super_call(uint64_t baseBits, uint64_t thisBits, uint32_t argc,
                           const uint64_t* argvBits) {
    recordHelperCall("bronze_super_call");
    Rooted<Value> base{superConstructorOf(baseBits)};
    // Rooted, because it is handed back AFTER the call — which allocates —
    // and the caller's own copy is the one the collector forwarded, not this.
    Rooted<Value> self{Value(thisBits)};
    return superConstruct(base, self, argc, argvBits);
}

uint64_t bronze_super_call_spread(uint64_t baseBits, uint64_t thisBits, uint64_t argsBits) {
    recordHelperCall("bronze_super_call_spread");
    Rooted<Value> base{superConstructorOf(baseBits)};
    Rooted<Value> self{Value(thisBits)};
    const Value argsVal(argsBits);
    if (!argsVal.isObject() || argsVal.asObject<HeapObjectHeader>()->flags != HeapKind::Array) {
        return superConstruct(base, self, 0, nullptr);
    }
    auto* arr = argsVal.asObject<ArrayHeader>();
    if (base.get().isObject() && base.get().asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        Value target, boundThis, boundArgs;
        if (!rtBoundFunctionState(base.get(), target, boundThis, boundArgs)) {
            // The common case, an implicit constructor forwarding its rest
            // array: the elements are handed over in place, read by the callee's
            // prologue before it can allocate.
            return superConstruct(base, self, arr->length,
                                  reinterpret_cast<const uint64_t*>(HeapValue::values(arr->elementsData())));
        }
    }
    // A proxy or a bound base allocates before it reads its arguments, and the
    // array's storage is not a root: copied into a rooted block first.
    Rooted<Value> argsRoot{argsVal};
    const uint32_t count = arr->length;
    RootedBlock block(count);
    for (uint32_t i = 0; i < count; ++i) block.set(i, argsRoot.get().asObject<ArrayHeader>()->getElem(i));
    return superConstruct(base, self, count, block.data());
}

// 9.1.1.3.4 GetThisBinding on a derived constructor's environment before
// `super()` has returned. The message is V8's, which is what a program that
// prints one compares against.
uint64_t bronze_this_unbound() {
    recordHelperCall("bronze_this_unbound");
    return rtThrowReferenceError(
               "Must call super constructor in derived class before accessing 'this' or "
               "returning from derived constructor")
        .rawBits();
}

// A `super()` after the receiver is bound. 13.3.7.1 constructs through the
// base first (step 6) — a NEW object, with the new.target of this
// construction, whose side effects are the base constructor's to have — and
// only BindThisValue (step 7) throws. The instance this constructor already
// has is never handed to the base a second time. The new.target comes from
// the lowering, because a `super()` in an arrow runs under the arrow call's.
uint64_t bronze_super_rebind(uint64_t baseBits, uint64_t argsBits, uint64_t newTargetBits) {
    recordHelperCall("bronze_super_rebind");
    Rooted<Value> base{superConstructorOf(baseBits)};
    Rooted<Value> args{Value(argsBits)};
    Rooted<Value> newTarget{Value(newTargetBits)};
    if (!base.get().isObject() ||
        (base.get().asObject<HeapObjectHeader>()->flags != HeapKind::Function &&
         base.get().asObject<HeapObjectHeader>()->flags != ProxyHeader::kFlags)) {
        return rtThrowTypeError(std::string(valueKindName(base.get())) + " is not a constructor")
            .rawBits();
    }
    const uint32_t count =
        args.get().isObject() && args.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array
            ? args.get().asObject<ArrayHeader>()->length
            : 0;
    RootedBlock block(count);
    for (uint32_t i = 0; i < count; ++i) {
        block.set(i, args.get().asObject<ArrayHeader>()->getElem(i));
    }
    rtConstructWithNewTarget(base, count, block.data(), newTarget);
    return rtThrowReferenceError("Super constructor may only be called once").rawBits();
}

// The first `super()` of a constructor, made from an arrow inside it. The
// base is called on the receiver exactly as `bronze_super_call_spread` calls
// it, with the constructor's new.target current again for the call: the
// arrow was entered as an ordinary call, which made it undefined.
uint64_t bronze_super_call_lexical(uint64_t baseBits, uint64_t thisBits, uint64_t argsBits,
                                   uint64_t newTargetBits) {
    recordHelperCall("bronze_super_call_lexical");
    NewTargetScope scope{Value(newTargetBits)};
    return bronze_super_call_spread(baseBits, thisBits, argsBits);
}

// 10.2.2 [[Construct]] step 10.c: a derived constructor's `return` of a value
// that is neither an object nor undefined.
uint64_t bronze_derived_return_error() {
    recordHelperCall("bronze_derived_return_error");
    return rtThrowTypeError("Derived constructors may only return object or undefined").rawBits();
}

uint64_t bronze_raise(int32_t kind, uint64_t messageBits) {
    recordHelperCall("bronze_raise");
    static constexpr ErrorKind kKinds[] = {ErrorKind::TypeError, ErrorKind::ReferenceError, ErrorKind::RangeError, ErrorKind::SyntaxError};
    return rtThrowError(kKinds[kind & 3], rtUtf8Chars(Value(messageBits).asString<StringHeader>())).rawBits();
}

// Derived constructor validation returns above. `bronze_template_object` lives in
// `rt_concat.cpp` to keep both files well under 1,000 lines.

}  // extern "C"

}  // namespace bronze::runtime
