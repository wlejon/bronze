#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/value.h"

namespace bronze {

// The primitives-only shape generated code is entered through; declared
// in the pure-C ABI registry (src/abi/bronze_abi.h) so a C++ class type
// can never leak into it — see the header for the sret-shift rationale.
using NativeFunctionCode = bronze_fn_code;

class Shape;
struct ObjectHeader;

namespace runtime {
// The shape every function starts at: a bare root (shape.h createBareRoot)
// over null, one per thread (rt_state.cpp).
Shape* rtFunctionShape();
}  // namespace runtime

// A function object. It begins with the object prefix every object value has
// (heap.h carriesShape) — the header, the shape word and the overflow block —
// and its own fields follow where a plain object's inline slots would be.
struct FunctionHeader {
    HeapObjectHeader header;
    // This function's NAMED own properties — what `C.staticMethod = ...` and a
    // class's `static` members are stored in — exactly as a plain object's
    // are, in a BARE shape (no inline Values) and the overflow block. The
    // header answers the rest of its own properties: `prototype` (below,
    // materialised on demand), `name` and `length`.
    //
    // The shape's root is NOT the function's [[Prototype]] (heap.h
    // shapeNamesPrototype; that is `parent` below): it names the chain its
    // statics inherit through — null for an ordinary function, the BASE
    // constructor for a class that `extends` one, which is what makes a static
    // member of a base class visible on a derived one (rt_prop_function.cpp
    // owns the order the two are asked in).
    Shape* shape{nullptr};
    HeapValue overflow;
    NativeFunctionCode code{nullptr};
    // The closure's captured environment, or undefined. A Value, not a raw
    // pointer, so the generic GC payload scan forwards it — as a `void*` it was
    // invisible to the collector.
    HeapValue env_record;
    // The flags word sits beside `code` and `env_record` on purpose: a direct
    // entry reads the three together (the word for its test, then the code and
    // the environment), and an object of this header starts 8-aligned, so
    // the three words (24..48) share the header's cache line more often than
    // not. After the other fields it was always a second line, which a call
    // of a cold closure (one closure per object, as a per-instance callback
    // is) paid for on every call.
    //
    // The BRONZE_ABI_FN_FLAG_* byte the compiler handed `create` — what the
    // SOURCE FORM decided about this object, which the header could not
    // otherwise know: an arrow, a method and a plain function expression are
    // the same code pointer with the same parameters, and only one of the
    // three is a constructor. The ABI header carries the bit meanings and why
    // they are not derivable here.
    //
    // A byte where `is_generator` was a bool, at the same offset: the generator
    // question was always one of these — `Object.prototype.toString` asks it —
    // and the async and constructibility answers arrive from the same place at
    // the same moment, so the three sharing a field is what stops one of them
    // being set and another forgotten.
    uint8_t function_flags{BRONZE_ABI_FN_FLAGS_ORDINARY};
    // Set by bronze_construct's ordinary path and nothing else: this function
    // object has been constructed once as a PLAIN constructor — not bound, not
    // a primitive-wrapper intrinsic — and its prototype/instance_shape pair
    // exists. The inline `new` fast path in generated code trusts the byte to
    // skip the helper's probes; it is sound because those probes answer by the
    // CODE pointer, which is fixed at creation, so no vetted function can
    // later start needing a slow path. bronze_abi.h pins the offset.
    bool construct_vetted{false};
    // Which NATIVE EXOTIC OBJECT a `new` of this function must allocate, or
    // `NativeBase::None` for the overwhelming majority that allocate the
    // ordinary plain instance (runtime/native_base.h names the codes).
    //
    // It is what makes `class MyMap extends Map {}` produce a Map: ECMA-262
    // has the BASE constructor allocate, through OrdinaryCreateFromConstructor
    // over NewTarget (10.1.13/10.1.14), and bronze allocates once up front in
    // `bronze_construct` — where the function being constructed IS NewTarget.
    // So the base's allocation decision has to be visible from the derived
    // constructor, and `bronze_class_extends` copies it down the chain when the
    // link is made rather than walking the chain on every construction.
    //
    // A non-None value also keeps `construct_vetted` false forever, which is
    // what stops the inline `new` fast path in generated code — it bump
    // allocates a PLAIN object and can express nothing else — from ever firing
    // for one of these.
    uint8_t native_base{0};
    // Whether this function's `prototype` is NON-WRITABLE and
    // NON-CONFIGURABLE, which is what every built-in constructor's is: 20.1.2.1
    // says so for `Object`, and the sibling clauses say it for the rest.
    // 10.2.4's `prototype` — the one an ordinary `function f() {}` gets — is
    // non-configurable but WRITABLE, and `f.prototype = X` in pre-class code is
    // exactly that writability being used, so the two cannot share an answer.
    //
    // A byte carved out of the padding below rather than a new field: every
    // offset in the static_asserts under this struct is an ABI fact read by
    // generated code, and growing the header would move `native_base`'s
    // neighbours. The word is still scanned as a Value, which is why the
    // padding that remains is still written (create() zeroes all of it).
    bool prototype_readonly : 1 {false};
    // Lockdown hardened this function while it had no own statics
    // (integrity.cpp, rtHarden): it is frozen, and stays at its shared shape
    // so the statics-less paths keep serving it (`f.call`, `f.length`) and its
    // reads stay cacheable without a private dictionary per intrinsic. The
    // function is frozen and hardened for real the first time anything
    // prepares it for an own write (rtEnsureFunctionProperties), so the write
    // meets a frozen object. Shares prototype_readonly's byte.
    bool harden_on_write : 1 {false};
    // Set when `.prototype` has been explicitly written or defined (including to
    // null or another non-object), so rtEnsureFunctionPrototype does not replace
    // an intentional non-object prototype with a freshly minted `{}`.
    bool prototype_assigned : 1 {false};
    // The program deleted the `name` or the `length` the header holds
    // (ownsHeaderKey). The fields keep their values: a stack trace still names
    // the function.
    bool name_deleted : 1 {false};
    bool length_deleted : 1 {false};
    // Set once a GLOBAL CONSTRUCTOR's table statics (`Array.isArray`,
    // `String.fromCharCode`) have been written into its own statics, and from
    // then on that is where they live: `rtGlobalConstructorMember` stops
    // answering them from the C table, so an assignment, a delete or a
    // defineProperty the program made is what a read sees. The table stays the
    // answer for every constructor the program never touched, which is all of
    // them in the common case. Another byte of the padding below.
    // Done once per constructor (statics_materialized bit 0); bits 1..6 store
    // the compiler's clamped instance inline-slot prediction (0..62), avoiding
    // a per-thread hash table lookup in rtInstanceInlineSlots. Another byte of
    // the padding below.
    static constexpr uint8_t kStaticsMaterializedBit = 0x01u;
    static constexpr uint8_t kPredictedSlotsShift = 1u;
    static constexpr uint8_t kPredictedSlotsMask = 0x3Fu;
    uint8_t statics_materialized{0};

    bool isStaticsMaterialized() const noexcept {
        return (statics_materialized & kStaticsMaterializedBit) != 0;
    }
    void setStaticsMaterialized() noexcept { statics_materialized |= kStaticsMaterializedBit; }
    uint32_t predictedInlineSlots() const noexcept {
        return (statics_materialized >> kPredictedSlotsShift) & kPredictedSlotsMask;
    }
    void setPredictedInlineSlots(uint32_t n) noexcept {
        statics_materialized = static_cast<uint8_t>(
            (statics_materialized & kStaticsMaterializedBit) |
            ((n & kPredictedSlotsMask) << kPredictedSlotsShift));
    }
    // The rest of this word, spelled out because the GC payload scan reads
    // the whole payload as Values and this word — two bools, one code byte
    // and padding — is one of them. A heap block is recycled memory, so padding
    // left unwritten holds OLD VALUE RESIDUE, and residue whose top two
    // bytes spell a heap tag sends the scan chasing a garbage payload —
    // whether it corrupts then depends on which bytes an unrelated change
    // shifted under it (this chunk's one-byte vet write was enough to turn
    // a green pixi GC-stress run into an environment-chain corruption).
    // create() zeroes these, so the word is a small integer, never a
    // plausible pointer.
    //
    // The three bytes hold the slot of the realm the function was made in
    // (Realm::slot, at most kMaxRealmSlot, so the word's top byte stays below
    // 0x80 and never spells a heap tag): a host calling into the function
    // enters that realm first (embed::call), the way 10.2.1 runs a function
    // in its [[Realm]]. 0 is "every realm's" — the intrinsics made before any
    // realm, and the natives, which are the thread's and shared.
    uint8_t realm_slot_bytes[3]{};
    // This function's `.prototype` object, or undefined until something asks
    // for it — a function that is never a constructor and whose prototype is
    // never decorated should not pay for the object, and closures are created
    // in loops.
    HeapValue prototype;
    // Root shape for objects `new`ed from this function; its prototype is
    // the object above. Non-moving, created with it, and reset if
    // `.prototype` is reassigned.
    class Shape* instance_shape{nullptr};
    // 10.2.9 SetFunctionName's answer: this function's own `name` property,
    // ARENA-interned so it is immortal and non-moving — the same bargain a
    // shape key makes, and the reason a raw pointer here is invisible to the
    // collector's payload scan (which follows only Values that point INTO the
    // heap) exactly as `instance_shape` above already is.
    //
    // NULL means the name was never recorded, which is not the same as the
    // empty string: an anonymous function expression really has `name === ""`
    // (10.2.9 via NamedEvaluation), while a native builtin has no key index to
    // name it with and so answers neither. `length` below shares that one flag,
    // because the two properties are created together by OrdinaryFunctionCreate
    // and a function that has one always has the other.
    struct StringHeader* name{nullptr};
    // The arity a short call is PADDED to, which is a fact about the calling
    // convention and NOT the `length` property: it counts every formal
    // parameter but the rest one, and is zero for a function that owns an
    // `arguments` object.
    uint32_t arity{0};
    // 10.2.10 SetFunctionLength's answer: the number of formal parameters
    // BEFORE the first one with a default or the rest one, which is a different
    // count from `arity` above and is why it is a second field rather than a
    // reuse of it. `function f(a, b = 1, ...c)` pads to 2 and has length 1.
    uint32_t length{0};

    // Whether `name`, or `length`, is still an own property out of the header.
    bool ownsHeaderName() const noexcept { return name != nullptr && !name_deleted; }
    bool ownsHeaderLength() const noexcept { return name != nullptr && !length_deleted; }
    bool ownsHeaderKey(std::string_view key) const noexcept {
        return key == "name" ? ownsHeaderName() : key == "length" && ownsHeaderLength();
    }
    void dropHeaderKey(std::string_view key) noexcept {
        if (key == "name") {
            name_deleted = true;
        } else {
            length_deleted = true;
        }
    }

    uint32_t realmSlot() const noexcept {
        return static_cast<uint32_t>(realm_slot_bytes[0]) |
               (static_cast<uint32_t>(realm_slot_bytes[1]) << 8) |
               (static_cast<uint32_t>(realm_slot_bytes[2]) << 16);
    }
    void setRealmSlot(uint32_t slot) noexcept {
        slot &= 0x7FFFFFu;
        realm_slot_bytes[0] = static_cast<uint8_t>(slot);
        realm_slot_bytes[1] = static_cast<uint8_t>(slot >> 8);
        realm_slot_bytes[2] = static_cast<uint8_t>(slot >> 16);
    }
    // This function object's own [[Prototype]], or UNDEFINED for "whatever the
    // intrinsic default for its kind is" — %Function.prototype% for an
    // ordinary function, %GeneratorFunction.prototype% for a generator, and so
    // on (builtin_object.cpp's `rtShapelessPrototypeOf` picks between them).
    //
    // It is a stored field because exactly one thing writes it and nothing can
    // derive it: 15.7.14 step 6 makes the BASE CONSTRUCTOR the derived class's
    // [[Prototype]], and `class D extends A` is the only syntax that produces
    // a function whose prototype is not its kind's default. Static inheritance
    // itself does not need this — `bronze_class_extends` roots D's statics
    // chain at A (the shape above), which is what makes `D.staticOfA()`
    // resolve — so what
    // was missing was only the answer to `Object.getPrototypeOf(D)`, which
    // reported %Function.prototype% for every class in the program.
    //
    // Eight bytes on every function object, closures in loops included. The
    // alternative was to recover the link by reading `D.prototype`'s own
    // prototype's `constructor` back, and that is a different question: a
    // program may reassign either, and 10.1.1's [[Prototype]] is fixed at
    // class definition and answers whatever it was given.
    HeapValue parent{Value::fromUndefined()};

    static FunctionHeader* create(Heap& heap, NativeFunctionCode code,
                                  Value env_record = Value::fromUndefined(), uint32_t arity = 0,
                                  uint32_t function_flags = BRONZE_ABI_FN_FLAGS_ORDINARY);
    static FunctionHeader* createCompiled(Heap& heap, NativeFunctionCode code, uint32_t arity,
                                          uint32_t length, uint32_t nameKey, uint32_t fnFlags,
                                          uint64_t envBits);

    // 10.2.2's two answers, asked of the object. `hasConstruct` gates
    // `bronze_construct`; `hasPrototypeProperty` gates whether one is ever
    // materialised, and they are separate because a generator function answers
    // false and true.
    bool hasConstruct() const noexcept {
        return (function_flags & BRONZE_ABI_FN_FLAG_CONSTRUCT) != 0;
    }
    bool hasPrototypeProperty() const noexcept {
        return (function_flags & BRONZE_ABI_FN_FLAG_PROTOTYPE) != 0;
    }
    bool isGeneratorFunction() const noexcept {
        return (function_flags & BRONZE_ABI_FN_FLAG_GENERATOR) != 0;
    }
    bool isAsyncFunction() const noexcept {
        return (function_flags & BRONZE_ABI_FN_FLAG_ASYNC) != 0;
    }
    // Not compiled from source text, so 20.2.3.5's NativeFunction string is
    // the whole of what `toString` can say about it — and the absence of
    // source for one of these is not a gap to report.
    bool isNativeCode() const noexcept {
        return (function_flags & BRONZE_ABI_FN_FLAG_NATIVE) != 0;
    }
    bool needsEnv() const noexcept {
        return (function_flags & BRONZE_ABI_FN_FLAG_NEEDS_ENV) != 0;
    }

    Value call(Value thisArg, uint32_t argc, Value* argv) const;

    // The function as the object its prefix makes it, for the shape machinery.
    ObjectHeader* object() noexcept { return reinterpret_cast<ObjectHeader*>(this); }
    const ObjectHeader* object() const noexcept { return reinterpret_cast<const ObjectHeader*>(this); }
    // Whether the function holds any named own property (a static) in its
    // shape: a key on the shape chain, or a dictionary. A derived class whose
    // statics chain is rooted at its base holds none until it is given one.
    bool hasOwnStatics() const noexcept;
};

// The Math direct-dispatch guard in generated code loads the code pointer to
// compare it against the intrinsic's exported symbol, so this one field's
// position — and the Function kind's number — are ABI facts.
static_assert(offsetof(FunctionHeader, code) == BRONZE_ABI_FN_CODE_OFFSET);
static_assert(HeapKind::Function == BRONZE_ABI_OBJ_FLAGS_FUNCTION);

// The object prefix, shared with every object value.
static_assert(offsetof(FunctionHeader, shape) == BRONZE_ABI_OBJ_SHAPE_OFFSET);
static_assert(offsetof(FunctionHeader, overflow) == BRONZE_ABI_OBJ_OVERFLOW_OFFSET);
// The fields the inline `new` fast path reads: the closure environment and
// arity for the direct code call, the instance shape for the allocation, and
// the vet byte that gates the whole path.
static_assert(offsetof(FunctionHeader, env_record) == BRONZE_ABI_FN_ENV_OFFSET);
static_assert(offsetof(FunctionHeader, prototype) == BRONZE_ABI_FN_PROTOTYPE_OFFSET);
static_assert(offsetof(FunctionHeader, instance_shape) == BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET);
static_assert(offsetof(FunctionHeader, name) == BRONZE_ABI_FN_NAME_OFFSET);
static_assert(offsetof(FunctionHeader, arity) == BRONZE_ABI_FN_ARITY_OFFSET);
static_assert(offsetof(FunctionHeader, length) == BRONZE_ABI_FN_LENGTH_OFFSET);
static_assert(offsetof(FunctionHeader, construct_vetted) == BRONZE_ABI_FN_CTOR_VETTED_OFFSET);
static_assert(offsetof(FunctionHeader, parent) == BRONZE_ABI_FN_PARENT_OFFSET);
// The word a direct entry tests whole (bronze_abi.h, BRONZE_ABI_FN_FLAG_DIRECT_CALL).
static_assert(offsetof(FunctionHeader, function_flags) == BRONZE_ABI_FN_FLAGS_WORD_OFFSET);
static_assert(offsetof(FunctionHeader, realm_slot_bytes) ==
              BRONZE_ABI_FN_FLAGS_WORD_OFFSET + BRONZE_ABI_FN_REALM_SHIFT / 8);
static_assert(sizeof(FunctionHeader::realm_slot_bytes) * 8 == 64 - BRONZE_ABI_FN_REALM_SHIFT);
// A direct entry's loads (the flags word, `code`, `env_record`) stay inside the
// first 48 bytes, right after the object prefix, so with 8-byte alignment they
// share the header's cache line more often than not.
static_assert(BRONZE_ABI_FN_FLAGS_WORD_OFFSET + 8 <= 48 && BRONZE_ABI_FN_ENV_OFFSET + 8 <= 48);
static_assert(sizeof(FunctionHeader) == BRONZE_ABI_FN_HEADER_BYTES);
// The method cache reads this byte (rt_method_call.cpp): a constructor-static
// method-cache entry latched before the statics were written down carries no
// epoch and answers only while it is still zero, as methodIcHit's does.
static_assert(offsetof(FunctionHeader, statics_materialized) == BRONZE_ABI_FN_FLAGS_WORD_OFFSET + 4);

// Whether compiled code may call `fn`'s code without the runtime: the
// predicate the method-call latch records in BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT.
// The function says so in its flags (BRONZE_ABI_FN_FLAG_DIRECT_CALL, no
// CLASS_CTOR, since a call of a class constructor must throw): set by the
// compiler on a compiled function, and by FunctionHeader::create on every
// native but the Object constructor, the one native that reads the
// new.target scope a direct entry would leave at the enclosing
// construction's (builtin_object_methods.cpp).
inline bool rtEntersWithoutScope(const FunctionHeader* fn) noexcept {
    if (!fn->code) return false;
    return (fn->function_flags & (BRONZE_ABI_FN_FLAG_DIRECT_CALL | BRONZE_ABI_FN_FLAG_CLASS_CTOR)) ==
           BRONZE_ABI_FN_FLAG_DIRECT_CALL;
}

// The trampoline (enter_js_msvc_x64.asm / enter_js.S): saves the caller's
// pinned register, loads the TLS block into it, calls `code`, restores it.
extern "C" uint64_t bronze_enter_js(bronze_fn_code code, uint64_t env_bits, uint64_t this_bits,
                                    uint32_t argc, const uint64_t* argv);
// The same, with the TLS block handed in instead of fetched (JsEntryContext).
extern "C" uint64_t bronze_enter_js_tls(bronze_fn_code code, uint64_t env_bits, uint64_t this_bits,
                                        uint32_t argc, const uint64_t* argv, void* tls);

// THE way the runtime invokes a function object's code — compiled or native,
// it makes no difference to the caller. Compiled code reads the TLS block
// through a register it expects its caller to have loaded (bronze_abi_tls.h,
// "the pinned register"), and a C++ caller has not; a bare `fn->code(...)`
// from C++ therefore runs the callee against whatever the register happens
// to hold. The trampoline is the only C++ -> compiled entry besides the
// module entry function, which loads the register itself.
using EnterJsHook = bool (*)(bronze_fn_code code, uint64_t env_bits, uint64_t this_bits,
                            uint32_t argc, const uint64_t* argv, uint64_t* out_result);

EnterJsHook rtGetEnterJsHook() noexcept;
void rtSetEnterJsHook(EnterJsHook hook) noexcept;

// A throw out of the callee continues as a C++ BrassException (exception.h),
// whichever engine ran it: compiled code's native raise leaves as one, and an
// interpreted frame's is translated here.
uint64_t rtEnterJs(bronze_fn_code code, uint64_t env_bits, uint64_t this_bits,
                   uint32_t argc, const uint64_t* argv);

// What rtEnterJs looks up on every entry and that cannot change while one
// runtime operation runs on one thread: the thread's enter hook (installed
// once, when an engine is) and its TLS block (whose entry also arms the
// thread's stack limit, which a nested entry from the same operation finds
// armed). A runtime operation that calls into compiled code many times — a
// sort's comparator, three.js's render list sorted every frame — takes it
// once and enters through rtEnterJsIn, which is rtEnterJs less the three
// thread-local lookups and the PLT call the trampoline made for the block.
struct JsEntryContext {
    EnterJsHook hook = nullptr;
    void* tls = nullptr;
    static JsEntryContext current() noexcept;
};

uint64_t rtEnterJsIn(const JsEntryContext& ctx, bronze_fn_code code, uint64_t env_bits,
                     uint64_t this_bits, uint32_t argc, const uint64_t* argv);

// Runs a compiled module's entry from C++. The entry loads the pinned
// register itself (il2mir); a throw out of it continues as rtEnterJs's does.
void rtCallModuleEntry(void (*entry)());

}  // namespace bronze
