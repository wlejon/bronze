// ECMA-262 13.10.2 `instanceof` and 7.3.22 OrdinaryHasInstance, paired with a
// GC-safe thread-local `(objShape, ctorInstanceShape, ctorPropsShape)` cache
// for non-native constructors whose chain carries no custom `@@hasInstance`.
//
// Why the cache needs no GC roots or sweep hooks:
//   - Every key pointer is a non-dictionary `Shape*` owned by the thread's
//     `NonMovingArena` (dictionary shapes, whose lifetime is tied to one
//     object, are refused on both probe and fill).
//   - The arena's destructor calls `Shape::forgetLookupMemo()`, which bumps
//     `proto_epoch`, invalidating every entry before any `Shape*` address can
//     be reused.
//   - Assigning or redefining `ctor.prototype` mints or updates
//     `ctor->instance_shape` (or clears it to null), changing `ctorInstShape`.
//   - Defining `ctor[Symbol.hasInstance]` transitions `ctor`'s own shape (its
//     statics) away from `ctorPropsShape`; defining `Base[Symbol.hasInstance]` on an
//     ancestor class or mutating any prototype link via `Object.setPrototypeOf`
//     bumps `proto_epoch`.

#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/native_base.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/symbol.h"
#include "runtime/tls_block.h"
#include "runtime/value.h"

namespace bronze::runtime {
namespace {

struct InstanceofCacheEntry {
    const Shape* objShape = nullptr;       // nullptr encodes a non-object (primitive) LHS
    const Shape* ctorInstShape = nullptr;  // non-null sentinel: populated iff != nullptr
    const Shape* ctorPropsShape = nullptr;
    uint64_t protoEpoch = 0;
    uint32_t realmSlot = 0;
    bool result = false;
};

// The `objShape` of an Array at the bare array shape (array.h): it is no
// subclass instance and holds no named property, so its answer depends
// on the constructor alone, as a primitive's does. `[x, y] instanceof Color`
// is how three.js and pixi tell an argument's form, and without an entry
// every such test walked the whole slow path.
inline const Shape* bareArrayKey() noexcept {
    static const char tag = 0;
    return reinterpret_cast<const Shape*>(&tag);
}
inline bool isBareArray(const HeapObjectHeader* hdr) noexcept {
    return hdr->flags == HeapKind::Array && reinterpret_cast<const ArrayHeader*>(hdr)->isBare();
}

// The key a constructor's statics contribute: its own shape, when no dictionary
// and when the chain it says nothing about is the default one — a function
// whose statics chain ends at null inherits through its [[Prototype]], which
// only an undefined `parent` (%Function.prototype%) leaves fixed.
inline const Shape* ctorStaticsKey(const FunctionHeader* fn, bool& ok) noexcept {
    const Shape* sh = fn->shape;
    ok = sh != nullptr && sh->readCacheable() &&
         (sh->prototypeValue().isObject() || fn->parent.isUndefined());
    return sh;
}

// Direct-mapped, so two hot (object shape, constructor) pairs on one entry
// evict each other at every test: at 64 entries pixi_text's 2000 tests a
// frame missed on 38% and took the rooted walk; at 256 they hit.
constexpr uint32_t kInstanceofCacheBits = 8;
constexpr uint32_t kInstanceofCacheEntries = 1u << kInstanceofCacheBits;
thread_local InstanceofCacheEntry t_instanceofCache[kInstanceofCacheEntries];

inline uint32_t instanceofCacheIndex(const Shape* objShape, const Shape* ctorInstShape,
                                     const Shape* ctorPropsShape) noexcept {
    const uint64_t h =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(objShape)) * 0x9E3779B97F4A7C15ULL ^
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctorInstShape)) * 0xBF58476D1CE4E5B9ULL ^
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctorPropsShape)) * 0x94D049BB133111EBULL;
    return static_cast<uint32_t>(h >> (64 - kInstanceofCacheBits));
}

// Verifies that `obj`'s prototype walk up to `targetProto` (or the end of the
// chain) crosses only shape-carrying objects — never a Proxy link whose
// `getPrototypeOf` trap can run user code without moving `proto_epoch`.
bool objectChainCacheable(Value obj, Value targetProto) noexcept {
    if (!obj.isObject()) return true;
    const auto* firstHdr = obj.asObject<HeapObjectHeader>();
    if (isBareArray(firstHdr)) return true;
    if (!HeapKind::shapeNamesPrototype(firstHdr->flags)) return false;
    const Shape* firstShape = reinterpret_cast<const ObjectHeader*>(firstHdr)->shape;
    if (!firstShape || !firstShape->readCacheable()) return false;

    Value cur = obj;
    for (uint32_t depth = 0; depth <= 1000; ++depth) {
        const uint16_t kind = cur.asObject<HeapObjectHeader>()->flags;
        if (!HeapKind::shapeNamesPrototype(kind)) {
            // Non-Proxy shapeless ancestors terminate `rtOrdinaryHasInstance`
            // without running traps; only Proxy is dynamic.
            return kind != HeapKind::Proxy;
        }
        const Shape* sh = cur.asObject<ObjectHeader>()->shape;
        const Value next = sh ? sh->prototypeValue() : Value::fromUndefined();
        if (!next.isObject()) return true;
        if (next.rawBits() == targetProto.rawBits()) return true;
        cur = next;
    }
    return false;
}

}  // namespace

bool rtOrdinaryHasInstance(Value ctor, Value obj) {
    // Step 2, before step 3 looks at the receiver: a bound function answers
    // as its target, through the whole InstanceofOperator (the target's own
    // `Symbol.hasInstance` included).
    if (Value target, boundThis, boundArgs; rtBoundFunctionState(ctor, target, boundThis, boundArgs)) {
        return bronze_instanceof(obj.rawBits(), target.rawBits());
    }
    if (!obj.isObject()) return false;

    Rooted<Value> objRoot{obj};
    Rooted<Value> ctorRoot{ctor};
    Rooted<Value> protoRoot{Value::fromUndefined()};

    if (ctorRoot.get().rawBits() == rtObjectNamespace().rawBits()) {
        protoRoot.set(rtObjectPrototype());
    } else {
        if (!rtIsCallableValue(ctorRoot.get())) return false;
        // An array is an Array and a function a Function. Any other object
        // may still inherit from one (`Object.create([])`, an object whose
        // chain holds a function: rt_exotic_link.cpp), so it walks its chain
        // for the intrinsic prototype below.
        if (rtIsArrayConstructor(ctorRoot.get())) {
            if (objRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Array) return true;
            protoRoot.set(rtArrayPrototypeObject());
        } else if (rtIsFunctionConstructor(ctorRoot.get())) {
            // The byte-store family and a RegExp need no arm: each carries a
            // shape, so the chain walk below answers `instanceof` for the
            // intrinsic constructors and a subclass alike (7.3.22 step 4).
            if (objRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Function) return true;
            protoRoot.set(rtFunctionPrototypeObject());
        } else if (ctorRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
            // 7.3.22 step 3: `Get(C, "prototype")` — through the proxy's own
            // [[Get]] (10.5.8), so a `get` trap sees the read; step 4 makes a
            // non-object answer a TypeError rather than a false.
            Rooted<Value> key{rtMakeString("prototype")};
            protoRoot.set(rtProxyGet(ctorRoot.get(), key.get(), ctorRoot.get()));
            if (!protoRoot.get().isObject()) {
                rtThrowTypeError("Function has non-object prototype in instanceof check");
                return false;
            }
        } else {
            rtEnsureFunctionPrototype(ctorRoot);
            protoRoot.set(ctorRoot.get().asObject<FunctionHeader>()->prototype);
            if (!protoRoot.get().isObject()) {
                rtThrowTypeError("Function has non-object prototype in instanceof check");
                return false;
            }
        }
    }

    const uint16_t objKind = objRoot.get().asObject<HeapObjectHeader>()->flags;
    if (!HeapKind::shapeNamesPrototype(objKind) && objKind != HeapKind::Proxy) {
        if (protoRoot.get().rawBits() == rtObjectPrototype().rawBits()) {
            return true;
        }
        if (objRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
            protoRoot.get().rawBits() == rtFunctionPrototypeObject().rawBits()) {
            return true;
        }
        // A function's is what its [[GetPrototypeOf]] says (a class's parent,
        // what Object.setPrototypeOf gave it): the walk below.
        if (objKind != HeapKind::Function) {
            // A SUBCLASS instance of an exotic kind does have a chain, at its
            // shape's root (runtime/native_base.h) — so `sub instanceof
            // MySubArray` walks it here rather than answering the false that every
            // other exotic receiver gets. An instance that is not a subclass has
            // no such root and falls straight through, unchanged.
            Rooted<Value> chain{rtExoticSubclassPrototype(objRoot.get())};
            for (uint32_t depth = 0;
                 chain.get().isObject() && depth < ObjectHeader::kMaxPrototypeDepth; ++depth) {
                if (protoRoot.get().rawBits() == chain.get().rawBits()) return true;
                ObjectHeader* next = chain.get().asObject<ObjectHeader>()->protoAncestor(1);
                if (!next) break;
                chain.set(Value::fromObject(next));
            }
            return false;  // arrays, typed arrays
        }
    }

    // The walk compares OBJECT IDENTITY at each link, which is why the
    // prototype has to be materialized above: a constructor whose
    // `.prototype` was never read has no object yet, and creating a
    // different one per test would answer false for its own instances.
    //
    // Step 4 is `O.[[GetPrototypeOf]]()` per link: a plain link answers from
    // its shape, a PROXY link from its `getPrototypeOf` trap (10.5.1) — which
    // is user code, so the walker is a root — and any other kind ends the
    // walk, its members being answered beside the value rather than found on
    // an object the chain could reach.
    Rooted<Value> cur{objRoot.get()};
    for (uint32_t depth = 0; depth <= 1000; ++depth) {
        Value next = Value::fromUndefined();
        const uint16_t kind = cur.get().asObject<HeapObjectHeader>()->flags;
        if (HeapKind::shapeNamesPrototype(kind)) {
            Shape* shape = cur.get().asObject<ObjectHeader>()->shape;
            next = shape ? shape->prototypeValue() : Value::fromUndefined();
        } else if (kind == HeapKind::Proxy) {
            next = rtProxyGetPrototypeOf(cur.get());
        } else {
            // An exotic link (an array, a function made a prototype:
            // rt_exotic_link.cpp), whose [[GetPrototypeOf]] is the ordinary
            // one, answered for its kind.
            const uint64_t call[1] = {cur.get().rawBits()};
            next = Value(objectGetPrototypeOf(0, 0, 1, call));
        }
        if (!next.isObject()) return false;
        if (protoRoot.get().rawBits() == next.rawBits()) return true;
        cur.set(next);
    }
    rtThrowTypeError("prototype chain too deep (a cycle?)");
}

namespace {

// An `instanceof` site's cell (bronze_instanceof_cell below): the constructor it
// certifies (GC-rooted via rtPublishInstanceofCell), plus an optional memoized
// receiver shape and boolean answer.
void fillCell(uint64_t* cell, uint64_t ctorBits, const Shape* inst,
              const Shape* memoShape = nullptr, bool memoAnswer = false) {
    rtPublishInstanceofCell(cell, ctorBits, inst, memoShape, memoAnswer);
}

bool ctorAllowsStubCell(const FunctionHeader* fn) noexcept {
    if (!fn->prototype.isObject()) return false;
    if (fn->instance_shape != nullptr) {
        if (fn->instance_shape->isDictionary() ||
            fn->instance_shape->prototypeValue().rawBits() != fn->prototype.rawBits()) {
            return false;
        }
    }
    if (!fn->isNativeCode()) return fn->instance_shape != nullptr;
    const Value ctor = Value::fromObject(const_cast<FunctionHeader*>(fn));
    if (Value target, boundThis, boundArgs; rtBoundFunctionState(ctor, target, boundThis, boundArgs)) {
        return false;
    }
    if (rtIsArrayConstructor(ctor) || rtIsFunctionConstructor(ctor) ||
        ctor.rawBits() == rtObjectNamespace().rawBits()) {
        return false;
    }
    const uint64_t proto = fn->prototype.rawBits();
    return proto != rtObjectPrototype().rawBits() && proto != rtArrayPrototypeObject().rawBits() &&
           proto != rtFunctionPrototypeObject().rawBits();
}

// `bronze_instanceof`, and with `cell` a site's cell (below) to fill too.
bool instanceofImpl(uint64_t objBits, uint64_t ctorBits, uint64_t* cell) {
    const Value ctorVal(ctorBits);
    const Value objVal(objBits);

    // Zero-allocation direct-mapped probe before constructing shadow-stack roots.
    if (ctorVal.isObject() && ctorVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const auto* ctorFn = ctorVal.asObject<FunctionHeader>();
        const Shape* ctorInst = ctorFn->instance_shape;
        if (ctorInst != nullptr && ctorAllowsStubCell(ctorFn)) {
            bool propsOk = false;
            const Shape* ctorProps = ctorStaticsKey(ctorFn, propsOk);
            if (propsOk) {
                bool objOk = false;
                const Shape* objShape = nullptr;
                if (!objVal.isObject()) {
                    objOk = true;
                } else {
                    const auto* objHdr = objVal.asObject<HeapObjectHeader>();
                    if (HeapKind::shapeNamesPrototype(objHdr->flags)) {
                        objShape = reinterpret_cast<const ObjectHeader*>(objHdr)->shape;
                        objOk = (objShape != nullptr && !objShape->isDictionary());
                    } else if (isBareArray(objHdr)) {
                        objShape = bareArrayKey();
                        objOk = true;
                    }
                }
                if (objOk) {
                    const bronze_tls_block* tls = rtTls();
                    const uint64_t epoch = tls->proto_epoch;
                    const uint32_t realm = static_cast<uint32_t>(tls->realm_slot);
                    const InstanceofCacheEntry& e =
                        t_instanceofCache[instanceofCacheIndex(objShape, ctorInst, ctorProps)];
                    if (e.ctorInstShape == ctorInst && e.objShape == objShape &&
                        e.ctorPropsShape == ctorProps && e.protoEpoch == epoch &&
                        e.realmSlot == realm) {
                        // The entry was filled for this constructor, so it
                        // certifies the constructor as the cell does.
                        if (cell != nullptr) {
                            const Shape* memoShape = nullptr;
                            if (objVal.isObject()) {
                                const auto* objHdr = objVal.asObject<HeapObjectHeader>();
                                if (objShape == bareArrayKey()) memoShape = rtArrayShape();
                                else if (objHdr->flags == HeapKind::Plain || objHdr->flags == HeapKind::TypedArray) {
                                    memoShape = objShape;
                                }
                            }
                            fillCell(cell, ctorBits, ctorInst, memoShape, e.result);
                        }
                        return e.result;
                    }
                }
            }
        }
    }

    Rooted<Value> objRoot{objVal};
    Rooted<Value> ctorRoot{ctorVal};

    if (!ctorRoot.get().isObject()) {
        rtThrowTypeError("Right-hand side of 'instanceof' is not an object");
        return false;
    }

    // Fast path for ordinary Function constructors whose chain has no custom
    // `[Symbol.hasInstance]` property and ends at `%Function.prototype%`
    // (whose `[Symbol.hasInstance]` is non-writable and non-configurable).
    if (ctorRoot.get().asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const FunctionHeader* cur = ctorRoot.get().asObject<FunctionHeader>();
        // Read before anything below can run user code (a proxy's trap on
        // the receiver's chain): a cell is filled only when nothing moved it.
        const uint64_t epochBefore = rtTls()->proto_epoch;
        const PropertyKey hasInstProp = PropertyKey::forSymbol(rtSymbolHasInstance());
        bool ancestorsMarked = true;
        for (uint32_t depth = 0; cur != nullptr && depth < 16; ++depth) {
            {
                PropertyInfo info;
                const Shape* sh = cur->shape;
                if (sh && sh->lookupProperty(hasInstProp, info)) break;
                const bool frozenDict = sh != nullptr && sh->isDictionary() && sh->readCacheable();
                if (depth > 0 && (!sh || (!sh->used_as_prototype && !frozenDict))) {
                    ancestorsMarked = false;
                }
            }
            if (cur->parent.isUndefined()) {
                const bool answer = rtOrdinaryHasInstance(ctorRoot.get(), objRoot.get());
                if (cell != nullptr) {
                    const auto* fn0 = ctorRoot.get().asObject<FunctionHeader>();
                    if (!fn0->prototype.isObject() && !fn0->prototype_assigned && fn0->hasPrototypeProperty()) {
                        rtEnsureFunctionPrototype(ctorRoot);
                    }
                }
                const auto* liveCtor = ctorRoot.get().asObject<FunctionHeader>();
                const Shape* fillInst = liveCtor->instance_shape;
                bool fillPropsOk = false;
                const Shape* fillProps = ctorStaticsKey(liveCtor, fillPropsOk);
                const Shape* ctorSh = liveCtor->shape;
                const bool cellPropsOk = ctorSh != nullptr &&
                                         (ctorSh->prototypeValue().isObject() || liveCtor->parent.isUndefined());
                const bool allowsCell = ancestorsMarked && ctorAllowsStubCell(liveCtor);
                const bool cellCtorOk = cellPropsOk && allowsCell;
                const bool cellChainOk = cellCtorOk && objectChainCacheable(objRoot.get(), liveCtor->prototype);
                if (cell != nullptr && cellCtorOk && rtTls()->proto_epoch == epochBefore) {
                    const Shape* memoShape = nullptr;
                    if (cellChainOk && objRoot.get().isObject()) {
                        const auto* hdr = objRoot.get().asObject<HeapObjectHeader>();
                        if (isBareArray(hdr)) memoShape = rtArrayShape();
                        else if (hdr->flags == HeapKind::Plain || hdr->flags == HeapKind::TypedArray ||
                                 hdr->flags == HeapKind::RegExp) {
                            memoShape = objRoot.get().asObject<ObjectHeader>()->shape;
                        }
                    }
                    if (fillInst != nullptr ||
                        (!answer && (!objRoot.get().isObject() || memoShape != nullptr))) {
                        fillCell(cell, ctorRoot.get().rawBits(), fillInst, memoShape, answer);
                    }
                }
                const bool objChainOk = fillPropsOk && allowsCell &&
                                        objectChainCacheable(objRoot.get(), liveCtor->prototype);
                if (objChainOk && fillInst != nullptr) {
                    {
                        const Shape* fillObjShape = nullptr;
                        if (objRoot.get().isObject()) {
                            const auto* hdr = objRoot.get().asObject<HeapObjectHeader>();
                            fillObjShape = isBareArray(hdr) ? bareArrayKey()
                                                               : objRoot.get().asObject<ObjectHeader>()->shape;
                        }
                        const bronze_tls_block* tls = rtTls();
                        InstanceofCacheEntry& dst = t_instanceofCache[instanceofCacheIndex(
                            fillObjShape, fillInst, fillProps)];
                        dst.objShape = fillObjShape;
                        dst.ctorInstShape = fillInst;
                        dst.ctorPropsShape = fillProps;
                        dst.protoEpoch = tls->proto_epoch;
                        dst.realmSlot = static_cast<uint32_t>(tls->realm_slot);
                        dst.result = answer;
                    }
                }
                return answer;
            }
            if (cur->parent.isObject() &&
                cur->parent.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
                cur = cur->parent.asObject<FunctionHeader>();
            } else {
                break;
            }
        }
    }

    Rooted<Value> hasInstKey{Value::fromSymbol(rtSymbolHasInstance())};
    Value handler(bronze_elem_get(ctorRoot.get().rawBits(), hasInstKey.get().rawBits()));

    if (!handler.isNull() && !handler.isUndefined()) {
        if (handler.isObject() &&
            handler.asObject<HeapObjectHeader>()->flags == HeapKind::Function &&
            handler.asObject<FunctionHeader>()->code == rtFunctionHasInstanceBuiltin) {
            return rtOrdinaryHasInstance(ctorRoot.get(), objRoot.get());
        }
        if (!rtIsCallableValue(handler)) {
            rtThrowTypeError("Symbol.hasInstance is not a function");
            return false;
        }
        uint64_t arg = objRoot.get().rawBits();
        uint64_t res = bronze_dynamic_call(handler.rawBits(), ctorRoot.get().rawBits(), 1, &arg);
        return bronze_truthy(res);
    }

    if (ctorRoot.get().rawBits() == rtObjectNamespace().rawBits()) {
        return rtOrdinaryHasInstance(ctorRoot.get(), objRoot.get());
    }

    if (!rtIsCallableValue(ctorRoot.get())) {
        rtThrowTypeError("Right-hand side of 'instanceof' is not callable");
        return false;
    }
    return rtOrdinaryHasInstance(ctorRoot.get(), objRoot.get());
}

}  // namespace

extern "C" bool bronze_instanceof(uint64_t objBits, uint64_t ctorBits) {
    recordHelperCall("bronze_instanceof");
    return instanceofImpl(objBits, ctorBits, nullptr);
}

// An `instanceof` site's CELL (one of the module's element cells,
// codegen-brass/elem_cells.h; bronze_abi_layout.h
// BRONZE_ABI_INSTANCEOF_CELL_*) certifies one constructor: a non-native
// function at the cell's instance and statics shapes, while the prototype
// epoch is the cell's, has no `Symbol.hasInstance` of its own or on any
// function it inherits from (an own one changes its statics shape; the
// ancestors are marked prototypes, so one added there bumps the epoch), and
// its `prototype` is the object it held when the cell was filled (a
// reassignment swaps the instance shape). For such a constructor 13.10.2
// InstanceofOperator is OrdinaryHasInstance, the walk of the receiver's
// chain the module's stub (il_prop_stubs.cpp build_instanceof_stub) makes
// itself, through plain objects, without a call.
extern "C" bool bronze_instanceof_cell(uint64_t objBits, uint64_t ctorBits, uint64_t* cell) {
    recordHelperCall("bronze_instanceof");
    return instanceofImpl(objBits, ctorBits, cell);
}

}  // namespace bronze::runtime
