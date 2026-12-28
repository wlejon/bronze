#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/callee_text.h"
#include "runtime/exception.h"
#include "runtime/proxy.h"
#include "runtime/fn.h"
#include "runtime/selfhost.h"
#include "runtime/gc.h"
#include "runtime/ic_harvest.h"
#include "runtime/ic_hot.h"
#include "runtime/native_fn_memo.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/realm.h"
#include "runtime/regexp.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_prop_mega.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/root_remset.h"
#include "runtime/rt_state.h"
#include "runtime/tls_block.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

#include <cstring>

namespace bronze::runtime {

namespace {

// Way-1 displacement (the site contract's WAY 1 section, bronze_abi.h):
// before way 0 is overwritten for a DIFFERENT guard, a healthy PLAIN-receiver
// DIRECT resident is copied into words 6-9, so the two shapes of a
// polymorphic site — three.js's recursive `updateMatrixWorld` over a tree of
// Object3D/Mesh/Scene — each keep an entry instead of relatching forever.
// A shape-keyed SLOT entry moves too: two receiver shapes that each carry
// the method as an OWN closure (three.js's `renderer.setMode(...)` over a
// WebGLBufferRenderer and a WebGLIndexedBufferRenderer, both built with
// `this.setMode = setMode`) otherwise relatched on every alternation, a
// full by-name read per call. Generated code's way-1 arm tests the direct
// bit and a zero high half, so a SLOT resident never hits there; what it does
// is make the site FULL, so the stub probes the thread's (shape, key) table,
// which the miss's read filled, and methodIcHit answers it below. An EXOTIC
// entry's word 0 carries the sentinel bit and never moves. The env copy in
// word 9 is a registered value cell exactly as word 3 is
// (bronze_register_method_ic_cells registers both), which is what keeps the
// copy current across a flip; a SLOT entry's is undefined.
void displaceMethodWay0(uint64_t* icEntry, uint64_t newWord0) {
    const uint64_t w0 = icEntry[0];
    if (w0 == 0 || w0 == newWord0) return;
    if (w0 & BRONZE_ABI_METHOD_IC_EXOTIC_BIT) return;
    const uint64_t arityWord = icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD];
    const bool slotForm = (arityWord >> BRONZE_ABI_METHOD_IC_SLOT_SHIFT) != 0;
    if (!slotForm && icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD] == 0) return;
    icEntry[BRONZE_ABI_METHOD_IC_WAY1_CODE_WORD] = icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD];
    icEntry[BRONZE_ABI_METHOD_IC_WAY1_ARITY_WORD] = arityWord;
    icEntry[BRONZE_ABI_METHOD_IC_WAY1_ENV_WORD] = icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD];
    icEntry[BRONZE_ABI_METHOD_IC_WAY1_EPOCH_WORD] = icEntry[BRONZE_ABI_METHOD_IC_EPOCH_WORD];
    icEntry[BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD] = w0;
}

// A DIRECT entry's arity word: the callee's arity, with the direct-entry bit
// when compiled code may call it without the runtime (bronze_abi.h,
// BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT). Both are facts about the function
// object the entry latches, which the entry's guard keeps the one it calls.
//
// A compiled callee entered directly records arity 0: its wrapper reads an
// absent argument as undefined itself (bronze_abi.h, "padding a short call"),
// so generated code's one test, `(word ^ direct bit) <= argc`, enters it for
// any argument count. A native keeps its arity, which it may read argv up to.
uint64_t directArityWord(const FunctionHeader* fn) {
    if (!rtEntersWithoutScope(fn)) return fn->arity;
    const uint64_t arity = fn->isNativeCode() ? fn->arity : 0;
    return arity | BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT;
}

static_assert(BRONZE_ABI_METHOD_IC_WAY1_EPOCH_WORD * 8 < BRONZE_ABI_IC_SITE_SIZE,
              "a method site's words must fit the site");

// The EXOTIC-receiver latch: an Array, a typed-array view, a RegExp, or a
// global-constructor function receiver, whose method is a native builtin from
// an immutable C table. The entry is the DIRECT form under a kind guard
// instead of a shape guard — bronze_abi.h's method-site contract states the
// word 0 encoding and why the bare-shape clause is the complete shadowing
// story. What makes each latch sound:
//
//   Array: the probe's way 0 holds the ARRAY-METHOD sentinel, which the read
//   path fills only when the answer came from the method table, the receiver
//   was at the bare array shape, and the array-method get IC is enabled
//   (rt_prop.cpp) — and that table cannot change, because
//   `Array.prototype` is frozen (lockdown.h).
//
//   Typed arrays: the native-member memo (runtime/native_fn_memo.h) answers
//   (kind, key) with the interned ladder native and nothing else — a fill is
//   refused for anything that is not one — so `memo == callee` proves the
//   read answered from the C ladder. A memo that has not filled simply never
//   latches here.
//
//   A Map, a Set and the weak pair are ordinary objects with a real prototype
//   and take the ordinary shape-guarded method IC like any class instance.
//
// Loads, compares and stores only — no allocation, like the caller. Answers
// whether it installed, so a Function receiver it declines can be offered to
// the statics latch below.
// The PRIMITIVE-receiver latch (bronze_abi.h's method-site contract, the
// primitive form): a STRING or NUMBER `this` whose method was read off
// `String.prototype`'s (`Number.prototype`'s) own slots. The probe is the scratch site the read
// filled, and it is what proves where the answer came from — its shape is
// the intrinsic's, at depth 0, a data slot, and that slot holds the callee.
// The entry is the SLOT form against the INTRINSIC: the env word names the
// holder (it is a collector-forwarded cell, and a slot hit never reads it as
// an env), the aux word pins the holder's shape, and the hit reads the
// slot's live value — so `String.prototype.charCodeAt = f`, which overwrites
// a slot without moving the shape, is seen on the next call. Loads, compares
// and stores only: the probe being real means the intrinsic was built by the
// walk that filled it, so `rtStringPrototype` here is a fetch and not a build.
bool latchPrimitiveMethodIc(uint64_t* icEntry, Value thisVal, Value fnVal,
                            const InlineCache& probe) {
    // A number's kind word is BRONZE_ABI_METHOD_IC_KIND_NUMBER and its holder
    // `Number.prototype` (`n.toString(16)`): the same proof off the same
    // probe, which numberMember fills as stringMember does.
    const bool number = thisVal.isNumber();
    if (!number && !thisVal.isString()) return false;
    if (!probe.isRealShape() || probe.isAccessor() || probe.isAbsent()) {
        return false;
    }
    if (fnVal.asObject<HeapObjectHeader>()->flags != HeapKind::Function) return false;
    const Value proto = number ? rtNumberPrototype() : rtStringPrototype();
    if (!proto.isObject()) return false;
    const auto* holder = proto.asObject<ObjectHeader>();
    const Shape* strIcShape = number ? nullptr : rtStringPrimitiveIcShapeIfBuilt();
    const bool matchesHolder = probe.realDepth() == 0 && probe.cached_shape == holder->shape;
    const bool matchesStrIc =
        !number && strIcShape != nullptr && probe.realDepth() == 1 && probe.cached_shape == strIcShape;
    if (!matchesHolder && !matchesStrIc) return false;
    if (holder->getSlot(probe.cached_slot).rawBits() != fnVal.rawBits()) return false;
    const uint64_t kind = number ? BRONZE_ABI_METHOD_IC_KIND_NUMBER : BRONZE_ABI_TAG_STRING;
    const uint64_t newWord0 = (kind << BRONZE_ABI_METHOD_IC_KIND_SHIFT) | BRONZE_ABI_METHOD_IC_EXOTIC_BIT;
    displaceMethodWay0(icEntry, newWord0);
    icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(holder->shape);
    icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD] = 0;
    icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD] =
        (static_cast<uint64_t>(probe.cached_slot) + 1) << BRONZE_ABI_METHOD_IC_SLOT_SHIFT;
    icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD] = proto.rawBits();
    icEntry[0] = newWord0;
    return true;
}

bool latchExoticMethodIc(uint64_t* icEntry, const HeapObjectHeader* objHdr, Value fnVal,
                         const FunctionHeader* fn, const InlineCache& probe, uint32_t keyIndex) {
    // The original env rule, verbatim: only a callee that can be called with
    // undefined may have its env omitted from the entry. Every latchable
    // native satisfies it (rtNativeFunction creates env-free), but the latch
    // asks the object rather than trusting the table's provenance.
    if (fn->needsEnv() && !fn->env_record.isUndefined() &&
        fn->env_record.rawBits() != fnVal.rawBits()) {
        return false;
    }
    const uint16_t kind = objHdr->flags;
    uint64_t auxOffset = 0;
    uint64_t guardBits = 0;
    // Only the typed-array view's form is epoch-guarded (its method lives on a
    // prototype a program may patch); the other two answer from C tables.
    uint64_t epochWord = 0;
    if (kind == HeapKind::Array) {
        if (!probe.isArrayMethod()) return false;
        // The SHAPE guard: the receiver still at the bare array shape, so no
        // own property, subclass prototype or integrity level can answer
        // ahead of the table.
        const auto* arr = reinterpret_cast<const ArrayHeader*>(objHdr);
        if (!arr->isBare()) return false;
        icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(arr->shape);
        auxOffset = BRONZE_ABI_OBJ_SHAPE_OFFSET;
    } else if (kind == TypedArrayHeader::kFlags) {
        // A view is a shape-carrying object whose methods live on
        // %TypedArray%.prototype, two links up — the plain DIRECT form's
        // depth >= 1 case exactly, and it takes the plain form's soundness
        // argument: the receiver's shape fixes its [[Prototype]] and so the
        // holder and the function, and an own-property add or a prototype
        // swap transitions that shape. Generated code's shape arm is Plain
        // receivers only, so the same guard is spelled in the EXOTIC encoding
        // with the CODE-guard clause: the u64 at the view's SHAPE word must
        // equal the latched Shape* in the aux word. A Shape is immortal and
        // non-moving, so the raw pointer is a sound witness, and the aux word
        // is never a Value.
        //
        // The probe must be the fill the read just made for THIS shape from
        // the chain (a depth-0 own data property is a per-instance function
        // the SLOT form exists for; the view's own slots hold no method the
        // read could have found there except an expando, and that is the case
        // it declines).
        if (!probe.isRealShape() || probe.isAccessor() || probe.isAbsent()) return false;
        if (probe.realDepth() == 0) return false;
        // A program may put its own function on the view's chain
        // (`Float32Array.prototype.set = f`); this form holds builtins only,
        // which is what lets a hit call it without the generated-code entry
        // (methodIcHit's `native`), so that callee takes the ordinary path.
        if (!fn->isNativeCode()) return false;
        const auto* view = reinterpret_cast<const TypedArrayHeader*>(objHdr);
        if (probe.cached_shape != view->object.shape) return false;
        icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(view->object.shape);
        epochWord = probe.cached_epoch;
        auxOffset = offsetof(TypedArrayHeader, object.shape);
        guardBits = BRONZE_ABI_METHOD_IC_CODE_GUARD_BIT;
    } else if (kind == RegExpHeader::kFlags) {
        // A RegExp is the view's case one link shorter: a shape-carrying
        // object whose builtins (`exec`, `test`) live on `RegExp.prototype`,
        // read through the ordinary walk (rt_prop.cpp; `lastIndex`, the one
        // name its header answers, is no function and fills nothing). The
        // same form and the same argument: the shape word against the latched
        // Shape*, the probe's epoch, and builtins only. Without it every
        // `re.exec(s)` was a by-name read and a refused latch.
        if (!probe.isRealShape() || probe.isAccessor() || probe.isAbsent()) return false;
        if (probe.realDepth() == 0) return false;
        if (!fn->isNativeCode()) return false;
        const auto* re = reinterpret_cast<const RegExpHeader*>(objHdr);
        if (probe.cached_shape != re->object.shape) return false;
        icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(re->object.shape);
        epochWord = probe.cached_epoch;
        auxOffset = offsetof(RegExpHeader, object.shape);
        guardBits = BRONZE_ABI_METHOD_IC_CODE_GUARD_BIT;
    } else if (kind == DataViewHeader::kFlags) {
        if (!probe.isRealShape() || probe.isAccessor() || probe.isAbsent()) return false;
        if (probe.realDepth() == 0) return false;
        if (!fn->isNativeCode()) return false;
        const auto* dv = reinterpret_cast<const DataViewHeader*>(objHdr);
        if (probe.cached_shape != dv->object.shape) return false;
        icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(dv->object.shape);
        epochWord = probe.cached_epoch;
        auxOffset = offsetof(DataViewHeader, object.shape);
        guardBits = BRONZE_ABI_METHOD_IC_CODE_GUARD_BIT;
    } else if (kind == HeapKind::Function) {
        // A global constructor's static (`Array.isArray`, `String.raw`):
        // answered FIRST on the function-receiver ladder from a fixed C table
        // keyed by the RECEIVER'S code pointer, ahead even of its own statics
        // (rt_prop.cpp) — until the program writes to that constructor's
        // statics, the answer is a pure function of (receiver code, key); the
        // epoch below covers the case where it has. The witness walks
        // the same table with raw code pointers (no allocation), and the hit
        // guard re-checks the live receiver's code word against the aux word —
        // the one identity a moving collector never rewrites.
        const auto* recvFn = reinterpret_cast<const FunctionHeader*>(objHdr);
        if (!recvFn->code) return false;
        const std::string& keyStr = rtKeyString(keyIndex);
        if (rtGlobalConstructorStaticMatches(recvFn->code, keyStr, fn->code)) {
            icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(recvFn->code);
            auxOffset = offsetof(FunctionHeader, code);
            guardBits = BRONZE_ABI_METHOD_IC_CODE_GUARD_BIT;
            // Once the program has written to this constructor's statics they
            // live in its own slots, where an assignment or a delete can
            // replace the one just read — so the entry is good only until the
            // next such write, and every one of them bumps the
            // prototype-mutation epoch (rtPrepareFunctionOwnWrite). The
            // witness above still holds: the read found the table's own
            // function there.
            epochWord = protoMutationEpoch();
        } else if (recvFn->shape != nullptr && !recvFn->shape->isDictionary() &&
                   recvFn->shape->root != nullptr && recvFn->shape->root->prototype.isNull() &&
                   recvFn->parent.isUndefined() && fn->isNativeCode() &&
                   rtIntrinsicConstructorName(
                       Value::fromObject(const_cast<FunctionHeader*>(recvFn))) == nullptr &&
                   (keyStr == "call" || keyStr == "apply" || keyStr == "bind" ||
                    keyStr == "toString")) {
            PropertyInfo ownInfo;
            if (recvFn->shape->lookupProperty(PropertyKey::forString(rtKeyHeader(keyIndex)),
                                              ownInfo)) {
                return false;
            }
            const Value fpVal = rtFunctionPrototypeObject();
            if (!fpVal.isObject()) return false;
            // %Function.prototype%'s own member, read by a receiver with no
            // statics and no statics chain (the bare function shape, which the
            // SHAPE guard below keeps it at), under the epoch every write to
            // %Function.prototype% moves.
            const ObjectHeader* fpBox = fpVal.asObject<FunctionHeader>()->object();
            PropertyInfo info;
            if (!fpBox->shape ||
                !fpBox->shape->lookupProperty(PropertyKey::forString(rtKeyHeader(keyIndex)),
                                              info) ||
                info.accessor || fpBox->getSlot(info.slot).rawBits() != fnVal.rawBits()) {
                return false;
            }
            icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD] = reinterpret_cast<uint64_t>(recvFn->shape);
            auxOffset = BRONZE_ABI_OBJ_SHAPE_OFFSET;
            guardBits = 0;
            epochWord = protoMutationEpoch();
        } else {
            return false;
        }
    } else {
        return false;
    }
    const uint64_t newWord0 = (auxOffset << BRONZE_ABI_METHOD_IC_BOX_SHIFT) |
                              (static_cast<uint64_t>(kind) << BRONZE_ABI_METHOD_IC_KIND_SHIFT) |
                              guardBits | BRONZE_ABI_METHOD_IC_EXOTIC_BIT;
    // An exotic install may still displace a PLAIN resident to way 1 — a
    // site mixing an array with a plain receiver keeps both entries.
    displaceMethodWay0(icEntry, newWord0);
    icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD] = reinterpret_cast<uint64_t>(fn->code);
    icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD] = directArityWord(fn);
    icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD] = BRONZE_ABI_UNDEFINED_BITS;
    icEntry[BRONZE_ABI_METHOD_IC_EPOCH_WORD] = epochWord;
    icEntry[0] = newWord0;
    return true;
}

// The FUNCTION-receiver STATICS latch: the call twin of the property read's
// `installStaticsCacheEntry` (rt_prop_function.cpp), for the receivers the
// exotic latch above declines — a class or an ordinary function whose members
// are its own shape-indexed slots rather than in a C table. `Object.defineProperty(this, …)` and `Object.defineProperties(this,
// …)` in three.js's `Object3D` constructor are the case that made it: %Object%
// is not one of `kCtors`, so nothing above could latch them and every instance
// built paid the helper twice.
//
// The entry it writes is the SLOT form, keyed on the function's shape, and the
// form is not a choice — it is the only one that stays sound here:
//
//   - DIRECT would cache a code pointer against a shape. Two different
//     classes can BE the same shape (`class A { static make(){} }` and
//     `class B { static make(){} }` share `{make}`), so a cached callee would
//     answer for a receiver it was never resolved from. SLOT caches only WHERE — and a shape is a key-to-slot map
//     and nothing else, so every object matching it holds the site's key at
//     that slot, in itself.
//   - SLOT also re-derives code, env and arity from the function object found
//     there at every hit, and re-checks that a Function is what is there at
//     all. That is what makes `A.make = somethingElse`, `delete A.make` (which
//     changes the function's shape) and a static replaced by a non-function all
//     land where they did before: the generated arm's own Function test, or
//     the helper's TypeError.
//
// Which is the same envelope the READ arm has, one check longer. So the two
// arms share a soundness argument as well as a predicate, and this adds no
// exposure the committed read side did not already carry.
//
// Generated code's statics arm reads way 0 only — the same way-0-only policy,
// for the same measured reason, as the read arm. Displaced into way 1, one of
// these is a SLOT entry keyed on a shape like any other: a receiver of that
// shape holds the key at that slot in itself, which is the whole of the SLOT
// form's argument.
//
// Loads, compares and stores only, like everything else here.
bool latchFunctionStaticsMethodIc(uint64_t* icEntry, Value fnRecvVal, Value calleeVal,
                                  const InlineCache& probe) {
    // The probe is the scratch site the read just filled. Only
    // `installStaticsCacheEntry` fills it for a function receiver, and only for
    // an own data property — so a real, non-flagged, depth-0 entry here IS
    // that fill, and anything else means the read was answered by the ladder
    // and there is nothing to cache.
    if (!probe.isRealShape() || probe.isAccessor() || probe.isAbsent()) return false;
    if (probe.realDepth() != 0) return false;
    ObjectHeader* box = fnRecvVal.asObject<FunctionHeader>()->object();
    // The shape the probe named must be the shape the receiver has NOW: the read
    // ran between the fill and here, and a shape that has since transitioned
    // would make the cached slot an unrelated property's.
    if (box->shape != probe.cached_shape) return false;
    if (!rtStaticsCacheable(fnRecvVal, box)) return false;
    // And the slot must still hold what the read returned. Cheap, and it is
    // the one line that ties the entry to the call about to be made rather
    // than to a lookup that agreed with it a moment ago.
    if (box->getSlot(probe.cached_slot).rawBits() != calleeVal.rawBits()) return false;

    if (box->shape->isDictionary()) {
        box->shape->dict->was_read_cached = true;
    }
    const uint64_t shapeWord = reinterpret_cast<uint64_t>(box->shape);
    const uint64_t codeWord =
        (calleeVal.isObject() &&
         calleeVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function)
            ? reinterpret_cast<uint64_t>(calleeVal.asObject<FunctionHeader>()->code)
            : 0;
    displaceMethodWay0(icEntry, shapeWord);
    icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD] = codeWord;
    icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD] =
        (static_cast<uint64_t>(probe.cached_slot) + 1) << BRONZE_ABI_METHOD_IC_SLOT_SHIFT;
    icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD] = BRONZE_ABI_UNDEFINED_BITS;
    icEntry[0] = shapeWord;
    return true;
}

// One latch for both method helpers. `probe` is the scratch site the property
// read just filled — a stack InlineCacheSite whose way 0, when it names the
// live receiver's shape as a plain DATA slot, says exactly where the method
// lives; every other outcome (accessor, absent, dictionary receiver, a ladder
// answer that fills nothing) leaves it unusable and the latch falls back to
// the original env-free rule — except the ARRAY-METHOD sentinel, which is the
// exotic latch's Array key above. `keyIndex` is the process-wide interned key,
// which only the exotic latch reads (the memo is keyed on it).
//
// The installable forms, and why each is sound, are the ABI header's
// METHOD-CALL site contract (bronze_abi.h); the short version:
//   depth 0  -> SLOT form: dispatch caches only the slot index. Same-shape
//               receivers can hold different functions there (host functions,
//               per-instance closures), so the callee is re-derived from the
//               receiver at every hit; CODE_WORD records the latched closure's
//               code pointer solely as a feedback-harvesting hint.
//   depth >= 1 -> DIRECT form, env included when the callee carries one,
//               guarded by shape AND the prototype-mutation epoch: the shape
//               fixes the holder chain, and the epoch moves on every change to
//               what that chain answers (a patched or shadowed method), so
//               with both current the function object — and its environment
//               record, written once at creation — is the one latched.
//   non-Plain receiver -> EXOTIC form, latchExoticMethodIc above; and, for a
//               FUNCTION it declines, the SLOT form keyed on the receiver's
//               statics BOX rather than on the receiver, which has no shape
//               of its own (latchFunctionStaticsMethodIc above). The words
//               mean exactly what the contract says they mean — a shape, and
//               a slot in the object that shape describes; which object that
//               is, is decided by the arm the live receiver's flags select,
//               not by anything stored in the entry.
// The env word is GC-safe because the module registered it as a value cell
// at init (bronze_register_method_ic_cells): the collector forwards it in
// place, so the cell reads current bits after every flip.
//
// GC discipline: called after the property read, so `thisVal`/`fnVal` must be
// the RE-DERIVED values from the caller's roots — the read may have collected
// — and everything here is loads and stores, never an allocation.
bool latchMethodIc(uint64_t* icEntry, Value thisVal, Value fnVal, const InlineCache& probe,
                   uint32_t keyIndex) {
    if (!icEntry) return false;
    if (!fnVal.isObject()) return false;
    // Another realm's function is called through bronze_dynamic_call every
    // time, which enters its realm (realm.h, CalleeRealmScope); a cached
    // entry would call its code in the caller's.
    if (fnVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const uint32_t slot = fnVal.asObject<FunctionHeader>()->realmSlot();
        if (slot != 0 && slot != rtCurrentRealmSlot()) return false;
    }
    if (!thisVal.isObject()) {
        return latchPrimitiveMethodIc(icEntry, thisVal, fnVal, probe);
    }
    auto* objHdr = thisVal.asObject<HeapObjectHeader>();
    auto* fnHdr = fnVal.asObject<HeapObjectHeader>();
    if (fnHdr->flags != HeapKind::Function) return false;
    auto* fn = reinterpret_cast<FunctionHeader*>(fnHdr);
    if (!fn->code) return false;
    // A call of a class constructor throws (bronze_dynamic_call says so), and
    // a DIRECT hit would run its body instead: it is never latched.
    if (fn->function_flags & BRONZE_ABI_FN_FLAG_CLASS_CTOR) return false;
    if (objHdr->flags != HeapKind::Plain) {
        // A non-Plain receiver has no shape word of its OWN to guard on, so
        // nothing below this line may run for one. The exotic latch either
        // installs its kind-guarded form or leaves the entry untouched; a
        // FUNCTION it declines is then offered its statics BOX's shape, which
        // is a shape word after all — just not the receiver's. The two are
        // disjoint by construction (the exotic Function form serves exactly the
        // `kCtors` receivers `rtStaticsCacheable` refuses), so the order is
        // for legibility rather than precedence.
        if (latchExoticMethodIc(icEntry, objHdr, fnVal, fn, probe, keyIndex)) return true;
        if (objHdr->flags == HeapKind::Function) {
            return latchFunctionStaticsMethodIc(icEntry, thisVal, fnVal, probe);
        }
        return false;
    }
    auto* obj = reinterpret_cast<ObjectHeader*>(objHdr);

    const uint64_t shapeWord = reinterpret_cast<uint64_t>(obj->shape);

    // Only a probe that names THIS receiver's shape as a data slot says where
    // the callee lives, and without that nothing about it may be cached: a
    // callee reached through an accessor, off a dictionary, or through a link
    // the fill refused could be a different function on the next call with no
    // shape or epoch moving. The shape re-check also guards a read that moved
    // the world: a fill describing an earlier shape of this receiver must not
    // be latched against its current one.
    if (!probe.isRealShape() || probe.isAccessor() || probe.isAbsent() ||
        probe.cached_shape != obj->shape) {
        return false;
    }
    if (probe.realDepth() == 0) {
        displaceMethodWay0(icEntry, shapeWord);
        icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD] = reinterpret_cast<uint64_t>(fn->code);
        icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD] =
            (static_cast<uint64_t>(probe.cached_slot) + 1) << BRONZE_ABI_METHOD_IC_SLOT_SHIFT;
        icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD] = BRONZE_ABI_UNDEFINED_BITS;
        icEntry[BRONZE_ABI_METHOD_IC_EPOCH_WORD] = 0;
        icEntry[0] = shapeWord;
        return true;
    }
    // On the chain: the DIRECT form, valid while the epoch the probe was filled
    // at is current. An env-free callee (or one whose env is itself — the
    // self-reference bronze_create_function writes for a capture-free
    // function, which its code never reads) is called with undefined; one
    // carrying an env caches it.
    const bool envFree = !fn->needsEnv() || fn->env_record.isUndefined() ||
                         fn->env_record.rawBits() == fnVal.rawBits();
    displaceMethodWay0(icEntry, shapeWord);
    icEntry[BRONZE_ABI_METHOD_IC_CODE_WORD] = reinterpret_cast<uint64_t>(fn->code);
    icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD] = directArityWord(fn);
    icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD] =
        envFree ? BRONZE_ABI_UNDEFINED_BITS : fn->env_record.rawBits();
    icEntry[BRONZE_ABI_METHOD_IC_EPOCH_WORD] = probe.cached_epoch;
    icEntry[0] = shapeWord;
    return true;
}

// Every latch, then the env words it may have written: a young env (or a young
// primitive-form holder) goes on its module's remembered set, so the next
// minor forwards it (root_remset.h). On the miss path only, behind a property
// read; a store of an old env or of undefined costs a range test each.
void latchMethodIcAndNote(uint64_t* icEntry, Value thisVal, Value fnVal,
                          const InlineCache& probe, uint32_t keyIndex) {
    // While harvesting: a call that missed and latched nothing met a receiver
    // the site's ways cannot hold (ic_harvest.h rtIcHarvestNoteUncached), and
    // one that latched is a way the site had, kept past its eviction
    // (rtIcHarvestNoteMethodLatch).
    bool latched = false;
    if (BRONZE_UNLIKELY(rtIcHarvestArmed()) && icEntry != nullptr) {
        constexpr size_t kWays0 = BRONZE_ABI_METHOD_IC_EPOCH_WORD + 1;
        uint64_t before[kWays0];
        std::memcpy(before, icEntry, sizeof before);
        latched = latchMethodIc(icEntry, thisVal, fnVal, probe, keyIndex);
        if (!latched || std::memcmp(before, icEntry, sizeof before) == 0) {
            rtIcHarvestNoteUncached(icEntry);
        } else {
            rtIcHarvestNoteMethodLatch(icEntry);
        }
    } else {
        latched = latchMethodIc(icEntry, thisVal, fnVal, probe, keyIndex);
    }
    if (!latched) return;
    rtNoteMethodIcEnvWords(icEntry);
    // The site's method row (bronze_abi_layout.h, "the METHOD ROWS"), which
    // generated code's way-0 guards read: way 0's guard words as they now are.
    rtMethodRowNoteWrite(icEntry);
}

// The site's latched entry, read exactly as the METHOD-CALL site contract
// (bronze_abi.h) says generated code reads it — every form, both ways — and
// dispatched on a hit. This is the helper's own hit path: a backend that
// inlines only some of the forms (or none) still gets the cached dispatch for
// the rest, at the price of the call, and the two readers cannot disagree
// because both follow the one contract. Loads and compares only until the
// dispatch; nothing here allocates before the callee runs.
//
// A DIRECT hit calls the cached code with the cached env under the same
// `NewTargetScope(undefined)` `bronze_dynamic_call` pushes, with fewer
// arguments than the cached arity extended with undefined the way the
// function object's own call adapts them. A SLOT hit re-derives the callee from
// the live slot and hands it to `bronze_dynamic_call`, the universal dispatch
// the contract names (Function test and TypeError included).
bool methodIcHit(uint64_t* icEntry, uint64_t thisBits, uint32_t keyIndex, uint32_t argc,
                 const uint64_t* argv, uint64_t& result) {
    if (!icEntry) return false;
    const uint64_t w0 = icEntry[0];
    if (w0 == 0) return false;
    const Value thisVal(thisBits);

    // `epochWord` is the word holding the entry's latch epoch, or -1 for a form
    // answered from an immutable C table and never epoch-guarded. `native`
    // says the latch proved the callee a runtime builtin (the EXOTIC form,
    // latchExoticMethodIc's contract): C++ that needs neither the generated-code
    // entry (no pinned TLS register, no interpreter tier to hand it to, no
    // dynamic module whose code it is) nor, with the direct-entry bit, a
    // NewTargetScope (rtEntersWithoutScope) — so it is called as the function
    // it is. Both were a third of a `view.set(src)` call.
    auto dispatchDirect = [&](const uint64_t* way, int epochWord, bool native) -> bool {
        if (epochWord >= 0 &&
            icEntry[epochWord] != static_cast<uint64_t>(protoMutationEpoch())) {
            return false;
        }
        const uint64_t arityWord = way[BRONZE_ABI_METHOD_IC_ARITY_WORD];
        if ((arityWord >> BRONZE_ABI_METHOD_IC_SLOT_SHIFT) != 0) return false;
        const auto code = reinterpret_cast<bronze_fn_code>(way[BRONZE_ABI_METHOD_IC_CODE_WORD]);
        if (!code) return false;
        const auto arity =
            static_cast<uint32_t>(arityWord & ~BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT);
        const bool scopeFree = (arityWord & BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT) != 0;
        if (native && scopeFree && (arity == 0 || argc >= arity)) {
            // A self-hosted builtin (selfhost.h) is compiled code: no scope,
            // but the generated-code entry.
            result = rtIsSelfHostedCode(reinterpret_cast<const void*>(code))
                         ? rtEnterJs(code, way[BRONZE_ABI_METHOD_IC_ENV_WORD], thisBits, argc, argv)
                         : code(way[BRONZE_ABI_METHOD_IC_ENV_WORD], thisBits, argc, argv);
            return true;
        }
        if (arity == 0 || argc >= arity) {
            NewTargetScope targetScope(Value::fromUndefined());
            result = rtEnterJs(code, way[BRONZE_ABI_METHOD_IC_ENV_WORD], thisBits, argc, argv);
            return true;
        }
        // Fewer arguments than the callee's parameters (`q.setFromEuler(e)`
        // of `setFromEuler(euler, update = true)`): extended with undefined
        // up to the arity, as FunctionHeader::call adapts them, and unrooted
        // for its reason (the callee's prologue roots its parameters before
        // it can allocate).
        constexpr uint32_t kPaddedArgsCap = 32;
        if (arity > kPaddedArgsCap) return false;
        uint64_t padded[kPaddedArgsCap];
        for (uint32_t i = 0; i < argc; ++i) padded[i] = argv[i];
        for (uint32_t i = argc; i < arity; ++i) padded[i] = Value::fromUndefined().rawBits();
        NewTargetScope targetScope(Value::fromUndefined());
        result = rtEnterJs(code, way[BRONZE_ABI_METHOD_IC_ENV_WORD], thisBits, arity, padded);
        return true;
    };
    auto dispatchSlot = [&](ObjectHeader* holder, uint64_t slotPlusOne) -> bool {
        const Value fn = holder->getSlot(static_cast<uint32_t>(slotPlusOne - 1));
        if (!fn.isObject() || fn.asObject<HeapObjectHeader>()->flags != HeapKind::Function) {
            return false;
        }
        result = bronze_dynamic_call(fn.rawBits(), thisBits, argc, argv);
        return true;
    };
    const uint64_t slotPlusOne =
        icEntry[BRONZE_ABI_METHOD_IC_ARITY_WORD] >> BRONZE_ABI_METHOD_IC_SLOT_SHIFT;

    if (!thisVal.isObject()) {
        // The PRIMITIVE form: the kind field carries the receiver's value tag,
        // the env word names the intrinsic holder, the aux word pins its shape.
        if ((w0 & BRONZE_ABI_METHOD_IC_EXOTIC_BIT) == 0) return false;
        const uint32_t kind =
            thisVal.isNumber() ? BRONZE_ABI_METHOD_IC_KIND_NUMBER : uint32_t{thisVal.tag()};
        if ((static_cast<uint32_t>(w0) >> BRONZE_ABI_METHOD_IC_KIND_SHIFT) != kind) return false;
        if (slotPlusOne == 0) return false;
        const Value holderVal(icEntry[BRONZE_ABI_METHOD_IC_ENV_WORD]);
        if (!holderVal.isObject()) return false;
        auto* holderHdr = holderVal.asObject<HeapObjectHeader>();
        if (holderHdr->flags != HeapKind::Plain) return false;
        auto* holder = reinterpret_cast<ObjectHeader*>(holderHdr);
        if (reinterpret_cast<uint64_t>(holder->shape) != icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD]) {
            return false;
        }
        return dispatchSlot(holder, slotPlusOne);
    }

    auto* hdr = thisVal.asObject<HeapObjectHeader>();
    if (w0 & BRONZE_ABI_METHOD_IC_EXOTIC_BIT) {
        // The EXOTIC form: kind guard, then the u64 at the carried offset
        // against the aux word (the bare shape, or the latched code or shape).
        const uint32_t kind = static_cast<uint32_t>(w0) >> BRONZE_ABI_METHOD_IC_KIND_SHIFT;
        if (hdr->flags != kind) return false;
        const uint64_t auxOffset = w0 >> BRONZE_ABI_METHOD_IC_BOX_SHIFT;
        uint64_t aux;
        std::memcpy(&aux, reinterpret_cast<const char*>(hdr) + auxOffset, sizeof(aux));
        if (aux != icEntry[BRONZE_ABI_METHOD_IC_AUX_WORD]) return false;
        if (kind == HeapKind::Function && auxOffset == BRONZE_ABI_OBJ_SHAPE_OFFSET &&
            !reinterpret_cast<const FunctionHeader*>(hdr)->parent.isUndefined()) {
            return false;
        }
        // Only an Array's method comes from a table nothing changes; the others
        // are read off objects the program can write to.
        const bool epochGuarded = kind != HeapKind::Array;
        return dispatchDirect(icEntry, epochGuarded ? BRONZE_ABI_METHOD_IC_EPOCH_WORD : -1,
                              /*native=*/true);
    }

    if (hdr->flags == HeapKind::Plain) {
        auto* obj = reinterpret_cast<ObjectHeader*>(hdr);
        const uint64_t shapeWord = reinterpret_cast<uint64_t>(obj->shape);
        if (shapeWord == w0) {
            if (slotPlusOne != 0) return dispatchSlot(obj, slotPlusOne);
            return dispatchDirect(icEntry, BRONZE_ABI_METHOD_IC_EPOCH_WORD, /*native=*/false);
        }
        // WAY 1 holds a plain-receiver DIRECT or SLOT entry.
        if (icEntry[BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD] == shapeWord) {
            const uint64_t slot1 =
                icEntry[BRONZE_ABI_METHOD_IC_WAY1_ARITY_WORD] >> BRONZE_ABI_METHOD_IC_SLOT_SHIFT;
            if (slot1 != 0) {
                // The stub reaches the helper with a way-1 SLOT resident only
                // when the (shape, key) table lost the pair; putting it back
                // is what lets the next call of this shape stay in the stub.
                rtMegaPropFillOwnSlot(obj->shape, keyIndex, static_cast<uint32_t>(slot1 - 1));
                return dispatchSlot(obj, slot1);
            }
            return dispatchDirect(icEntry + BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD,
                                  BRONZE_ABI_METHOD_IC_WAY1_EPOCH_WORD, /*native=*/false);
        }
        return false;
    }
    if (hdr->flags == HeapKind::Function) {
        // A function receiver takes the SLOT form against its own shape and
        // never a DIRECT entry (the contract's function-receiver rule).
        if (slotPlusOne == 0) return false;
        auto* obj = reinterpret_cast<ObjectHeader*>(hdr);
        if (reinterpret_cast<uint64_t>(obj->shape) != w0) return false;
        return dispatchSlot(obj, slotPlusOne);
    }
    return false;
}

}  // namespace

extern "C" {

uint64_t bronze_call_method(uint64_t thisBits, uint32_t keyIndex, uint32_t argc,
                            const uint64_t* argvBits, uint64_t* icEntry) {
    if (uint64_t hit; methodIcHit(icEntry, thisBits, keyIndex, argc, argvBits, hit)) {
        return hit;
    }
    Rooted<Value> thisRoot{Value(thisBits)};
    // A stack site, not the module's entry: the property machinery installs
    // shape/slot/depth facts here without the module's method-site words —
    // which mean different things (bronze_abi.h) — ever aliasing a property
    // entry. It holds a non-moving Shape* and integers only, so it needs no
    // rooting.
    InlineCacheSite scratch{};
    uint64_t fnBits = bronze_prop_get(thisBits, keyIndex, reinterpret_cast<uint64_t*>(&scratch));

    recordCallSite("bronze_call_method", fnBits);

    Rooted<Value> fnRoot{Value(fnBits)};
    latchMethodIcAndNote(icEntry, thisRoot.get(), fnRoot.get(), scratch.ways[0], keyIndex);

    if (!rtIsCallableValue(fnRoot.get())) return rtThrowNotCallable(fnRoot.get()).rawBits();
    return bronze_dynamic_call(fnRoot.get().rawBits(), thisRoot.get().rawBits(), argc, argvBits);
}

// The method `key` names on the frozen prototype of a builtin class, for a
// receiver of the class (lower/builtin_calls.cpp: an Array, a RegExp or a
// DataView), whatever has been made of the receiver itself.
uint64_t bronze_builtin_method(uint64_t thisBits, uint64_t keyBits) {
    Value proto;
    switch (Value(thisBits).asObject<HeapObjectHeader>()->flags) {
        case HeapKind::Array: proto = rtArrayPrototypeObject(); break;
        case RegExpHeader::kFlags: proto = rtRegExpPrototypeObject(); break;
        default: proto = rtDataViewInstanceShape()->root->prototype; break;
    }
    return bronze_elem_get(proto.rawBits(), keyBits);
}

uint64_t bronze_call_method_spread(uint64_t thisBits, uint32_t keyIndex, uint64_t argsArrBits,
                                   uint64_t* icEntry) {
    if (icEntry != nullptr && icEntry[0] != 0) {
        const Value argsVal(argsArrBits);
        if (argsVal.isObject() && argsVal.asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
            !rtArrayChainHoldsIndex(argsVal)) {
            const auto* arr = argsVal.asObject<ArrayHeader>();
            const uint32_t count = arr->length;
            if (count == 0) {
                if (uint64_t hit; methodIcHit(icEntry, thisBits, keyIndex, 0, nullptr, hit)) {
                    return hit;
                }
            } else if (count <= 16 && arr->elements.isPointer() &&
                       arr->head_offset <= arr->capacity &&
                       count <= arr->capacity - arr->head_offset) {
                uint64_t stackArgs[16];
                const Value* src = arr->elementsData();
                const uint64_t holeBits = Value::fromHole().rawBits();
                const uint64_t undefBits = Value::fromUndefined().rawBits();
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t bits = src[i].rawBits();
                    stackArgs[i] = bits == holeBits ? undefBits : bits;
                }
                if (uint64_t hit; methodIcHit(icEntry, thisBits, keyIndex, count, stackArgs, hit)) {
                    return hit;
                }
            }
        }
    }
    Rooted<Value> thisRoot{Value(thisBits)};
    Rooted<Value> argsRoot{Value(argsArrBits)};
    InlineCacheSite scratch{};
    uint64_t fnBits = bronze_prop_get(thisBits, keyIndex, reinterpret_cast<uint64_t*>(&scratch));

    recordCallSite("bronze_call_method_spread", fnBits);

    Rooted<Value> fnRoot{Value(fnBits)};
    latchMethodIcAndNote(icEntry, thisRoot.get(), fnRoot.get(), scratch.ways[0], keyIndex);

    return bronze_dynamic_call_spread(fnRoot.get().rawBits(), thisRoot.get().rawBits(),
                                      argsRoot.get().rawBits());
}

}  // extern "C"

}  // namespace bronze::runtime
