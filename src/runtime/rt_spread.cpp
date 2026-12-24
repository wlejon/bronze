// Spread, rest and the destructuring source check.
//
// What these have in common is a LENGTH that is not known where the code was
// generated: `[0, ...a, 4]` has as many elements as `a` had at that moment,
// `f(...args)` passes as many arguments, and `...rest` collects however many
// were left. Compiled code therefore builds a container and hands it here
// rather than emitting an indexed store per element.
//
// The iterable walk is the one for-of uses — index based, code points for a
// string — so a spread and a for-of over the same value visit exactly the same
// elements.

#include <cstdio>
#include <new>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/native_base.h"
#include "runtime/array.h"
#include "runtime/builtin_object.h"
#include "runtime/callee_text.h"
#include "runtime/exception.h"
#include "runtime/fatal.h"
#include "runtime/fn.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/proxy.h"
#include "runtime/realm.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_convert.h"
#include "runtime/rt_property.h"
#include "runtime/rt_receivers.h"
#include "runtime/selfhost.h"
#include "runtime/spread_plain.h"
#include "runtime/rt_roots.h"
#include "runtime/rt_state.h"
#include "runtime/string.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

namespace {

// The kind a `pattern.check` names, matching the immediate lowering emits.
constexpr uint32_t kPatternArray = 0;
constexpr uint32_t kPatternObject = 1;

// Append through the root: growth reallocates the element block and can move
// the array itself, so neither pointer survives the write.
void appendTo(Rooted<Value>& arrRoot, Rooted<Value>& val) {
    const uint32_t at = arrRoot.get().asObject<ArrayHeader>()->length;
    arrRoot.get().asObject<ArrayHeader>()->setElem(rtHeap(), at, val);
}

// %ThrowTypeError% (ECMA-262 10.2.4), as far as bronze can honestly go.
//
// A read of `arguments.callee` wants the function object of the RUNNING
// invocation. bronze's calling convention does not pass one: a compiled body is
// entered through its code pointer with `(env, this, arguments, ...params)`,
// and the FunctionHeader that wraps it is not among them — a direct typed call
// does not construct one at all. So 10.4.4's sloppy answer, which IS that
// function, cannot be produced without a new channel on every call in the
// program.
//
// Strict code's answer is a TypeError and bronze could give that exactly — but
// only by knowing which mode the function was written in, and strictness is a
// per-instruction fact in lowering that no IL function carries down to here. So
// one loud answer covers both modes and names the gap, which is the house rule
// applied to the alternative: a silent `undefined`, which is what a program
// feature-detecting `callee` used to read.
uint64_t argumentsCalleePill(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them").rawBits();
}

// The other half of the same gap, and the reason it is a second pill rather
// than an `undefined`.
//
// The callee a wrapper hands `bronze_arguments_object` is its own first
// parameter — the closure ENVIRONMENT — which is the function object only
// because `bronze_create_function` points `env_record` at the function itself
// when there is nothing to capture. A function that DOES capture is entered
// with a real environment record there, so a sloppy `arguments.callee` inside
// one would answer with an internal object that is not a JavaScript value at
// all: `typeof` says "object", and any property read on it is a hard error
// naming an unknown object kind. One loud refusal instead, at the read.
uint64_t argumentsCalleeCapturedPill(uint64_t, uint64_t, uint32_t, const uint64_t*) {
    return rtThrowTypeError("'callee' on the arguments object of a closure that captures an "
                            "enclosing binding is unsupported: bronze's calling convention "
                            "passes the captured environment where the function object would go")
        .rawBits();
}

// The arena-interned `callee` key. Interned once because every call that owns
// an `arguments` object defines this property, and a heap string per call would
// be an allocation the property never keeps.
StringHeader* calleeKey() {
    static thread_local StringHeader* key = nullptr;
    if (!key) {
        Rooted<Value> name{rtMakeString("callee")};
        key = StringHeader::internToArena(rtArena(), name.get().asString<StringHeader>());
    }
    return key;
}

// 10.2.11 step 6, on the array that stands in for the arguments object. The
// property is non-enumerable, which is both what the specification says and what
// keeps every existing walk over an arguments object unchanged: `for-in`,
// `Object.keys`, spread and `JSON.stringify` all ask for own enumerable keys,
// and console.log's array format skips accessors outright.
void installArgumentsCallee(Rooted<Value>& args, Value calleeVal, bool strict) {
    Rooted<Value> key{Value::fromString(calleeKey())};
    if (strict || !rtIsCallableValue(calleeVal)) {
        auto* code = strict ? &argumentsCalleePill : &argumentsCalleeCapturedPill;
        // 10.2.4.1: %ThrowTypeError% has `name` "" and `length` 0.
        Rooted<Value> pill{rtNativeFunction(reinterpret_cast<bronze_fn_code>(code), 0, "", 0)};
        ObjectHeader::defineAccessor(rtHeap(), rtArena(), args, key, pill, pill,
                                     /*enumerable=*/false);
    } else {
        Rooted<Value> val{calleeVal};
        args.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val, nullptr,
                                                     /*enumerable=*/false, /*defineOwn=*/true,
                                                     /*receiver=*/nullptr, /*refused=*/nullptr,
                                                     /*writable=*/true, /*configurable=*/true);
    }
}

bool isArray(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Array;
}

}  // namespace

// The brand, asked from outside: is this array the one an `arguments` binding
// holds? `callee` is the discriminator, and what makes it one is not the NAME —
// a program can write `a.callee = 1` on any array — but the SHAPE of the
// property: `installArgumentsCallee` defines a non-enumerable property (an accessor
// in strict mode or a data property in sloppy mode), and an assignment can only
// ever create an enumerable data property. So `!info.enumerable` is checked rather
// than mere presence, and nothing a program can write forges the answer.
//
// It is what `Object.prototype.toString` needs for step 5's "[[ParameterMap]]",
// and it costs a shape lookup on the side object rather than a walk.
bool rtIsArgumentsObject(Value v) {
    if (!isArray(v)) return false;
    // Through a ROOT, and only because of the FIRST call in a program:
    // `calleeKey` interns its name on first use, and interning starts with a
    // heap string — so exactly one call per process allocates here, and a
    // receiver held by value across it names a pre-collection address. The
    // symptom was a segfault in whatever read the array next, in the one
    // program whose first `Object.prototype.toString.call(anArray)` happened
    // to be the first call of all, under GC stress.
    Rooted<Value> self{v};
    StringHeader* key = calleeKey();
    PropertyInfo info;
    if (!rtArrayOwnNamed(self.get(), key, info)) return false;
    return !info.enumerable;
}

namespace {

void appendStringCodePoints(Rooted<Value>& out, Rooted<Value>& src) {
    const uint32_t srcLen = src.get().asString<StringHeader>()->getLength();
    if (srcLen == 0) return;
    StringHeader* const* latin1Chars = StringHeader::latin1CharTableInArena(rtArena());
    if (src.get().asString<StringHeader>()->isLatin1()) {
        const uint32_t base = out.get().asObject<ArrayHeader>()->length;
        ArrayHeader::setLength(rtHeap(), out, base + srcLen);
        ArrayHeader* arr = out.get().asObject<ArrayHeader>();
        const auto* bytes =
            reinterpret_cast<const uint8_t*>(src.get().asString<StringHeader>()->latin1Data());
        // Every Latin-1 unit resolves to an immortal arena string outside the GC
        // heap, so neither generational remembering nor SATB shading applies.
        auto* dst = reinterpret_cast<Value*>(arr->elementsData() + base);
        for (uint32_t i = 0; i < srcLen; ++i) {
            dst[i] = Value::fromString(latin1Chars[bytes[i]]);
        }
        return;
    }
    const uint16_t* u0 = src.get().asString<StringHeader>()->utf16Data();
    uint32_t cpCount = 0;
    for (uint32_t i = 0; i < srcLen; ++i) {
        ++cpCount;
        if (u0[i] >= 0xD800 && u0[i] <= 0xDBFF && i + 1 < srcLen &&
            u0[i + 1] >= 0xDC00 && u0[i + 1] <= 0xDFFF) {
            ++i;
        }
    }
    const uint32_t base = out.get().asObject<ArrayHeader>()->length;
    ArrayHeader::setLength(rtHeap(), out, base + cpCount);
    uint32_t writeAt = base;
    for (uint32_t i = 0; i < srcLen; ++i) {
        const uint16_t* u = src.get().asString<StringHeader>()->utf16Data();
        const uint16_t first = u[i];
        Value piece;
        if (first <= 0xFF) {
            piece = Value::fromString(latin1Chars[first]);
        } else if (first >= 0xD800 && first <= 0xDBFF && i + 1 < srcLen &&
                   u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            const uint16_t pair[2] = {first, u[i + 1]};
            ++i;
            piece = Value::fromString(StringHeader::createUTF16(rtHeap(), pair, 2));
        } else {
            piece = Value::fromString(StringHeader::createUTF16(rtHeap(), &first, 1));
        }
        out.get().asObject<ArrayHeader>()->elementsData()[writeAt++] = piece;
    }
}

// Every element of `src`, appended to `out`, through the iterator protocol — so
// `[...someSet]` and `f(...someMap)` walk the same way `for-of` does, which is
// the whole reason spread stopped being an index walk. A value with no
// @@iterator method raises the TypeError 7.4.2 defines rather than producing an
// empty result.
bool isPlainArraySource(Value v) {
    return v.isObject() && v.asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
           v.asObject<ArrayHeader>()->isBare();
}

void appendIterable(Rooted<Value>& out, Rooted<Value>& src) {
    if (src.get().isString() && rtStringIteratorPristine()) {
        appendStringCodePoints(out, src);
        return;
    }
    // An array at the bare array shape iterates as %Array.prototype.values%
    // does and nothing else can (iterator_records.cpp: the prototype and the
    // array iterator are frozen), so its elements are copied, a hole read as
    // `undefined`.
    if (isPlainArraySource(src.get()) && isPlainArraySource(out.get())) {
        ArrayHeader::appendRange(rtHeap(), out, src, 0,
                                 src.get().asObject<ArrayHeader>()->length,
                                 /*holesAsUndefined=*/true);
        return;
    }
    Rooted<Value> rec{Value(bronze_iter_open(src.get().rawBits()))};
    while (bronze_iter_step(rec.get().rawBits())) {
        Rooted<Value> elem{Value(bronze_iter_value(rec.get().rawBits()))};
        appendTo(out, elem);
    }
}

// Every copy this file performs is a THROWING one, and that is a fact about
// the operation rather than about the code that reached it: 7.3.25
// CopyDataProperties step 5.c.ii is CreateDataPropertyOrThrow and 20.1.2.1
// Object.assign step 5.c.ii.2 is `Set(to, nextKey, propValue, true)`. So a
// refusal here raises out of sloppy code as readily as out of strict, which is
// the one thing that separates these writes from the same refusal on the
// assignment path. Spelled once, so no arm below can hold a second opinion:
// `Object.assign(Object.freeze(o), {a: 1})` used to answer by doing nothing.
constexpr bool kSpreadWriteThrows = true;

// And the two copies are not the same WRITE. CopyDataProperties (a literal's
// `...src`, a rest pattern's object) is CreateDataPropertyOrThrow — it
// defines, so an inherited setter on the target's chain never runs; 20.1.2.1
// Object.assign is Set, which runs it. One walk over the source serves both,
// so which keys are copied and in what order is decided once.
enum class CopyWrite { Assign, Define };

// One key's write into `target`, by the copy's kind.
void writeKey(Rooted<Value>& target, Rooted<Value>& key, Rooted<Value>& val, CopyWrite mode) {
    if (mode == CopyWrite::Define) {
        bronze_elem_define(target.get().rawBits(), key.get().rawBits(), val.get().rawBits());
        return;
    }
    bronze_elem_set(target.get().rawBits(), key.get().rawBits(), val.get().rawBits(),
                    kSpreadWriteThrows);
}

// The keys a rest pattern already named (14.3.3.2's excludedNames), as the
// array `bronze_object_rest` was handed with every entry a string or a symbol;
// null for a spread, which copies them all. Asked BEFORE a key is read: an
// excluded property's getter does not run.
bool excludes(const Rooted<Value>* excluded, PropertyKey name) {
    if (!excluded) return false;
    const auto* keys = excluded->get().asObject<ArrayHeader>();
    for (uint32_t i = 0; i < keys->length; ++i) {
        if (PropertyKey::fromValue(keys->getElem(i)).matches(name)) return true;
    }
    return false;
}

// The same for a key held as a value: an index is compared by its spelling.
bool excludesKey(const Rooted<Value>* excluded, Rooted<Value>& key) {
    if (!excluded) return false;
    if (key.get().isString() || key.get().isSymbol()) {
        return excludes(excluded, PropertyKey::fromValue(key.get()));
    }
    Rooted<Value> text{rtElemKeyAsString(key.get())};
    return excludes(excluded, PropertyKey::fromValue(text.get()));
}

// A copy into a String exotic TARGET that 10.4.3 forbids.
bool stringTargetRefuses(Value stringData, const std::string& key) {
    return rtStringDataWriteRefused(stringData, key, kSpreadWriteThrows);
}

// One own property of a [[StringData]], copied into `target` if 10.4.3 makes
// it enumerable. False means the copy stopped — the target refused the key, or
// a write raised — and the caller must not go on to the next one.
//
// The attributes are READ off the property rather than restated here, which is
// what keeps `length` out of the result: 10.4.3.4 defines it non-enumerable and
// 10.4.3.5 defines an index enumerable, so `Object.assign({}, "ab")` is two
// properties and not three, and it is one place that decides that.
bool copyStringOwnProperty(Rooted<Value>& target, Rooted<Value>& stringData,
                           Rooted<Value>& stringTarget, const std::string& keyText,
                           CopyWrite mode, const Rooted<Value>* excluded) {
    StringOwnProperty own;
    if (!rtStringDataOwnProperty(stringData.get(), keyText, own)) return true;
    Rooted<Value> val{own.value};
    if (!own.enumerable) return true;
    if (stringTarget.get().isString() && stringTargetRefuses(stringTarget.get(), keyText)) {
        return false;
    }
    Rooted<Value> key{rtMakeString(keyText)};
    if (excludesKey(excluded, key)) return true;
    writeKey(target, key, val, mode);
    return true;
}

// Every own property a string contributes as a spread SOURCE, in 10.4.3.3's
// order: the indices ascending, then `length`. Both a primitive string and the
// object ToObject would box it into answer from the same characters, which is
// why this takes the [[StringData]] and never a wrapper.
void spreadStringSource(Rooted<Value>& target, Rooted<Value>& stringData,
                        Rooted<Value>& stringTarget, CopyWrite mode,
                        const Rooted<Value>* excluded) {
    const uint32_t length = stringData.get().asString<StringHeader>()->getLength();
    for (uint32_t i = 0; i < length; ++i) {
        if (!copyStringOwnProperty(target, stringData, stringTarget, std::to_string(i), mode,
                                   excluded)) {
            return;
        }
    }
    copyStringOwnProperty(target, stringData, stringTarget, "length", mode, excluded);
}

// One own enumerable property, copied into `target` under the same key. The
// key is an arena-interned shape string, so it is copied into the heap first:
// the result holds ordinary JS strings, never pointers into the shape arena.
void copyProperty(Rooted<Value>& target, Rooted<Value>& source, PropertyKey name,
                  CopyWrite mode) {
    Rooted<Value> key{name.isSymbol() ? name.toValue() : rtKeyAsValue(name.string())};
    Rooted<Value> val{source.get().asObject<ObjectHeader>()->getProp(rtHeap(), key)};
    if (mode == CopyWrite::Define) {
        // The name is the source shape's interned key, which is the form a
        // definition wants; the target's kind is the define's own question.
        rtCreateDataPropertyOrThrow(target, name, val, /*ic=*/nullptr);
        return;
    }
    // A proxy target's [[Set]] is its `set` trap; a direct shape write here
    // would be exactly the bypass the proxy exists to prevent.
    if (target.get().asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        rtProxySet(target.get(), key.get(), val.get(), kSpreadWriteThrows);
        return;
    }
    // Any target that is not an ordinary object — an array (an index in its
    // block, a name in its own shape), a function (its statics, `name`,
    // `prototype`), a typed array — takes the computed write, the one path
    // that knows where each kind keeps a key, and it reports its own refusals.
    if (!rtObjectIsPlain(target.get())) {
        bronze_elem_set(target.get().rawBits(), key.get().rawBits(), val.get().rawBits(),
                        kSpreadWriteThrows);
        return;
    }
    SetRefusal refusal = SetRefusal::None;
    target.get().asObject<ObjectHeader>()->setProp(rtHeap(), rtArena(), key, val,
                                                   /*ic=*/nullptr, /*enumerable=*/true,
                                                   /*defineOwn=*/false,
                                                   /*receiver=*/nullptr, &refusal);
    // A symbol has no spelling a message can quote back, so the position is
    // named instead of the key — the same substitution the symbol-keyed arm of
    // `bronze_elem_set` makes.
    rtReportSetRefusal(refusal, kSpreadWriteThrows,
                       name.isSymbol() ? "<symbol>" : rtUtf8Chars(name.string()));
}

void copyOwnEnumerable(Rooted<Value>& target, Rooted<Value>& src, CopyWrite mode,
                       const Rooted<Value>* excluded = nullptr);

}  // namespace

// 20.1.2.1 Object.assign's copy of one source: the walk `{ ...src }` makes,
// with each key ASSIGNED (Set) rather than defined.
void rtObjectAssignCopy(Rooted<Value>& target, Rooted<Value>& src) {
    copyOwnEnumerable(target, src, CopyWrite::Assign);
}

extern "C" {

// The source of a destructuring, checked ONCE before any element is read.
//
// Two things make it worth its own instruction. Destructuring `null` or
// `undefined` is a TypeError (7.3.20 RequireObjectCoercible, reached by
// 8.6.2 BindingInitialization), so it is raised here rather than left as a
// set of quietly `undefined` bindings. And checking up front is what lets
// every read below it name the CONSTRUCT that asked — without it,
// `const [a] = 5` would report a for-of error.
uint64_t bronze_pattern_check(uint64_t vBits, uint32_t kind) {
    recordHelperCall("bronze_pattern_check");
    Value v(vBits);
    if (v.isUndefined() || v.isNull()) {
        rtThrowTypeError(kind == kPatternArray
                             ? "array destructuring of null or undefined"
                             : "object destructuring of null or undefined");
        return vBits;
    }
    // An array pattern's source no longer needs a kind test here: `iter.open`
    // is the next instruction and 7.4.2 already raises for a value with no
    // @@iterator method. What survives is the null/undefined case, which
    // 8.6.2 reaches through RequireObjectCoercible BEFORE GetIterator and
    // which therefore has to name the CONSTRUCT rather than the protocol.
    (void)kPatternArray;
    (void)kPatternObject;
    return vBits;
}

BRONZE_NOINLINE static uint64_t restArgsSlow(uint32_t argc, const uint64_t* argv, uint32_t first,
                                            uint32_t count, uint32_t cap) {
    // The copy comes FIRST, before the array is made — this is RootedArgs' contract
    // ("read arguments from HERE and never from `argv` again"), and allocating
    // ahead of it broke exactly the case that contract is written for. `argv`
    // is only self-protecting when the caller is GENERATED code, whose block
    // lives in its GC root frame; the blocks builtins build for callbacks
    // (`builtin_array.cpp`'s `Value block[3]`, the JSON replacer's, the regexp
    // replacer's) are plain stack memory nothing scans. So
    // `items.map(function (...a) { ... })` collected while the array was made, moved
    // the elements the caller had already written into that block, and every
    // later iteration read a forwarded header — which still reports its old
    // tag, so it answered wrongly and silently rather than crashing.
    //
    // The array is made with room for every element (at least the floor every
    // array literal gets), so each store below is in place: no growth, no
    // allocation, and so no root per element.
    RootedArgs args(argc, argv);
    Rooted<Value> out{Value::fromObject(ArrayHeader::create(rtHeap(), cap))};
    ArrayHeader* arr = out.get().asObject<ArrayHeader>();
    for (uint32_t i = 0; i < count; ++i) arr->setElem(rtHeap(), i, args[first + i]);
    // Born with its NUMBERS / NO_CLAIM bit: `xs[i]` in the callee would
    // otherwise call the claim on every call's fresh array.
    arr->settleNumbers();
    return out.get().rawBits();
}

// `function f(a,...rest)` — the arguments past the fixed ones, as an array.
// Called from the generated call wrapper, which is the only place that can see
// the caller's real argument count.
uint64_t bronze_rest_args(uint32_t argc, const uint64_t* argv, uint32_t first) {
    recordHelperCall("bronze_rest_args");
    const uint32_t count = argc > first ? argc - first : 0;
    const uint32_t cap = count < BRONZE_ABI_ARRAY_MIN_CAPACITY ? BRONZE_ABI_ARRAY_MIN_CAPACITY : count;
    if (count <= 32) [[likely]] {
        if (Shape* shape = reinterpret_cast<Shape*>(bronze_tls_block_addr()->array_shape)) [[likely]] {
            Heap& heap = rtHeap();
            HeapObjectHeader* rawArr =
                heap.tryAllocateCellUninitialized(sizeof(ArrayHeader) - sizeof(HeapObjectHeader), Tag::Object);
            if (rawArr) {
                // Mark as NumberBlock before second allocation so raw payload is never scanned as Values if block fails.
                rawArr->flags = HeapKind::NumberBlock;
                if (HeapObjectHeader* block =
                        heap.tryAllocateCellUninitialized(static_cast<size_t>(cap) * sizeof(Value), Tag::Object)) {
                    auto* arr = reinterpret_cast<ArrayHeader*>(rawArr);
                    rawArr->flags = HeapKind::Array;
                    arr->shape = shape;
                    new (&arr->overflow) HeapValue(Value::fromUndefined());
                    arr->length = count;
                    arr->capacity = cap;
                    arr->head_offset = 0;
                    new (&arr->elements) HeapValue(Value::fromObject(block));
                    auto* dst = reinterpret_cast<uint64_t*>(block->payload<HeapValue>());
                    bool allNumbers = true;
                    for (uint32_t i = 0; i < count; ++i) {
                        const uint64_t bits = argv[first + i];
                        const Value v(bits);
                        if (v.isNumber()) {
                            dst[i] = bits;
                        } else if (v.isInt32()) {
                            dst[i] = Value::fromDouble(static_cast<double>(static_cast<int32_t>(v.payload()))).rawBits();
                        } else {
                            allNumbers = false;
                            dst[i] = bits;
                        }
                    }
                    const uint64_t hole = Value::fromHole().rawBits();
                    for (uint32_t i = count; i < cap; ++i) dst[i] = hole;
                    arr->reserved = allNumbers ? ArrayHeader::kElementsAreNumbers : ArrayHeader::kNumbersRefused;
                    block->flags = allNumbers ? HeapKind::NumberBlock : HeapKind::ValueBlock;
                    return Value::fromObject(arr).rawBits();
                }
            }
        }
    }
    return restArgsSlow(argc, argv, first, count, cap);
}

// The `arguments` object of one call: every argument the caller actually
// passed, in order. Built by the call wrapper for the same reason the rest
// array is — it is the only code that can see the real argument count.
//
// UNMAPPED, and an ordinary array: writing `arguments[0]` does not write the
// parameter, and `Array.isArray(arguments)` answers true where a spec engine
// answers false. Both are deliberate divergences.
//
// `callee` is the one own property the array is given, and it is what tells an
// arguments object apart from every other array — which is why the answer is a
// PROPERTY here rather than a name recognised on the array read path: `[].callee`
// is `undefined` and must stay `undefined`, and nothing else could distinguish
// the two receivers. 10.2.11 step 6 defines it on the unmapped object as an
// accessor pair whose halves are %ThrowTypeError%, so the shape of what is
// installed is the specification's; only the pill's contents differ.
uint64_t bronze_arguments_object(uint32_t argc, const uint64_t* argv, uint64_t calleeBits,
                                bool strict) {
    recordHelperCall("bronze_arguments_object");
    Rooted<Value> calleeRoot{Value(calleeBits)};
    Rooted<Value> args{Value(bronze_rest_args(argc, argv, 0))};
    installArgumentsCallee(args, calleeRoot.get(), strict);
    return args.get().rawBits();
}

// One argument, or `undefined` when the caller passed fewer. Every other
// function's wrapper reads argv unguarded, because `FunctionHeader::call` has
// already padded it up to the declared arity — and a function that owns an
// `arguments` object declares arity 0 precisely so that padding does NOT
// happen, since `f(1)` and `f(1, undefined)` must give `arguments.length` 1 and
// 2. Guarding the read is what that costs.
uint64_t bronze_arg_at(uint32_t argc, const uint64_t* argv, uint32_t index) {
    recordHelperCall("bronze_arg_at");
    if (index >= argc) return BRONZE_ABI_UNDEFINED_BITS;
    return argv[index];
}

void bronze_array_append(uint64_t arrBits, uint64_t valBits) {
    recordHelperCall("bronze_array_append");
    Rooted<Value> arr{Value(arrBits)};
    Rooted<Value> val{Value(valBits)};
    appendTo(arr, val);
}

// The claim generated code makes where `is.dense_array` with kDenseNumbers
// (il/il_op.h) finds the bit clear, and where a harvested build's element read
// does (il_elem_lowering.cpp): 1 when every element is now known to be a Number. Not a helper call
// the census counts — it is a cache refill, and counting it would make the
// census differ between a build that claims and one that does not.
uint32_t bronze_array_claim_numbers(uint64_t arrBits) {
    NoGcScope noGc;
    const Value arr(arrBits);
    if (!arr.isObject() || arr.asObject<HeapObjectHeader>()->flags != HeapKind::Array) return 0;
    return arr.asObject<ArrayHeader>()->claimNumbers() ? 1 : 0;
}

void bronze_array_append_hole(uint64_t arrBits) {
    recordHelperCall("bronze_array_append_hole");
    Rooted<Value> arr{Value(arrBits)};
    if (!arr.get().isObject() || arr.get().asObject<HeapObjectHeader>()->flags != HeapKind::Array) return;
    auto* header = arr.get().asObject<ArrayHeader>();
    const uint32_t at = header->length;
    header->setLength(rtHeap(), arr, at + 1);
}

void bronze_array_spread(uint64_t arrBits, uint64_t srcBits) {
    recordHelperCall("bronze_array_spread");
    Rooted<Value> arr{Value(arrBits)};
    Rooted<Value> src{Value(srcBits)};
    appendIterable(arr, src);
}

// `{...src }` — CopyDataProperties (ECMA-262 7.3.25) over own ENUMERABLE string
// keys, in own enumerable order, at the position the spread was written. Later
// keys overwrite earlier ones because this is an ordinary property write into
// the object being built.
//
// The SOURCE is put through ToObject (7.3.25 step 3, and 20.1.2.1 step 3.b for
// `Object.assign`), so what a primitive contributes is what its box's own
// enumerable properties are:
//
// - `null` and `undefined` contribute nothing and do not raise, which is step
//   3.a and what `{ ...maybeOptions }` relies on.
// - A STRING contributes its index properties — `{ ..."ab" }` is
//   `{ 0: "a", 1: "b" }` — because 10.4.3 makes them own and enumerable.
// - A number, a boolean or a symbol contributes nothing, because its box has
//   no own property at all. The box is not built even for a number, whose box
//   bronze can now make, for the reason builtin_object.cpp's `ownKeysOf` does
//   not build one: nothing is the COMPLETE answer rather than the one bronze
//   can reach, so allocating an object to read no keys off it buys nothing.
//
// The literal's copy DEFINES (CreateDataPropertyOrThrow): an `Object.prototype`
// setter for a key the source carries is not run, and the key becomes own.
void bronze_object_spread(uint64_t objBits, uint64_t srcBits) {
    recordHelperCall("bronze_object_spread");
    Rooted<Value> target{Value(objBits)};
    Rooted<Value> src{Value(srcBits)};
    copyOwnEnumerable(target, src, CopyWrite::Define);
}

}  // extern "C"

namespace {

void copyOwnEnumerable(Rooted<Value>& target, Rooted<Value>& src, CopyWrite mode,
                       const Rooted<Value>* excluded) {
    const Value srcVal = src.get();
    if (srcVal.isUndefined() || srcVal.isNull()) return;
    // Plain to plain, which is nearly every spread and assign a program runs.
    if (rtSpreadPlain(target, src, excluded, mode == CopyWrite::Assign)) return;

    // Asked once, outside the loops: only `Object.assign` with a primitive
    // string target ever produces one, and every other spread in the program
    // must not pay a key conversion per property to find that out.
    Rooted<Value> stringTarget;
    {
        Value data;
        if (rtStringWrapperData(target.get(), data)) stringTarget.set(data);
    }

    if (srcVal.isString()) {
        spreadStringSource(target, src, stringTarget, mode, excluded);
        return;
    }
    if (!srcVal.isObject()) return;  // a number, a boolean or a symbol: nothing to copy
    if (isArray(srcVal)) {
        // An array's own enumerable keys are its indices; `length` is not
        // enumerable and is deliberately not copied. A HOLE is not an own key
        // either, so `{...a }` after `delete a[1]` has no `'1'` at all — the
        // same set `Object.keys`, `for-in` and `in` report, which is the whole
        // point of asking one question in one way.
        const uint32_t length = srcVal.asObject<ArrayHeader>()->length;
        for (uint32_t i = 0; i < length; ++i) {
            if (!rtArrayOwnsIndex(src.get(), i, /*enumerableOnly=*/true)) continue;
            if (stringTarget.get().isString() &&
                stringTargetRefuses(stringTarget.get(), std::to_string(i))) {
                return;
            }
            Rooted<Value> key{Value::fromDouble(static_cast<double>(i))};
            if (excludesKey(excluded, key)) continue;
            // [[Get]], which runs an exotic element's getter.
            Rooted<Value> val{rtArrayIndexGet(src.get(), i)};
            writeKey(target, key, val, mode);
            // The write can now refuse, and copying the next index after that
            // raised would be the runtime continuing past an exception — which
            // `rtThrow` answers by killing the process, not by overwriting the
            // pending one. Every other arm of this walk already stopped here.
        }
        // Then its NAMED own enumerable properties, which 7.3.25 copies like
        // any other and 6.1.7.1 orders after the indices. `[...a]` drops them
        // and this does not, and neither is a special case: array spread is the
        // ITERATOR (23.1.3.41 walks `0..length`), object spread is the own
        // keys, and an array's named properties are own keys.
        for (StringHeader* named : rtArrayOwnNamedKeys(src.get())) {
            if (stringTarget.get().isString() &&
                stringTargetRefuses(stringTarget.get(), rtUtf8Chars(named))) {
                return;
            }
            Rooted<Value> key{rtKeyAsValue(named)};
            if (excludesKey(excluded, key)) continue;
            Rooted<Value> val{
                Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits()))};
            writeKey(target, key, val, mode);
        }
        return;
    }
    // A module namespace's own keys are not in a shape either, and it is the
    // one such kind with a COMPLETE answer: 10.4.6.2 gives the sorted export
    // names and 10.4.6.5 makes every one of them enumerable, so
    // CopyDataProperties has exactly this list and no symbol half to miss. The
    // names are arena-interned and immortal (namespace.cpp), which is what lets
    // the vector be held across the getter calls the reads below make.
    if (rtIsModuleNamespace(srcVal)) {
        for (StringHeader* name : rtModuleNamespaceKeys(src.get())) {
            if (stringTarget.get().isString() &&
                stringTargetRefuses(stringTarget.get(), rtUtf8Chars(name))) {
                return;
            }
            Rooted<Value> key{rtKeyAsValue(name)};
            if (excludesKey(excluded, key)) continue;
            // The read runs the export's getter, so it can throw; carrying on
            // to the next name would be the runtime continuing past an
            // exception.
            Rooted<Value> val{
                Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits()))};
            writeKey(target, key, val, mode);
        }
        return;
    }
    // A proxy SOURCE, as 7.3.25 CopyDataProperties spells it: the proxy's
    // [[OwnPropertyKeys]] (the `ownKeys` trap or the target's list), then for
    // each key its [[GetOwnProperty]] (the `getOwnPropertyDescriptor` trap or
    // the target's) to decide enumerability, then [[Get]] THROUGH the proxy so
    // a `get` trap observes every read. Three traps, in that order, because a
    // handler may carry any subset of them and CopyDataProperties asks all
    // three.
    if (srcVal.asObject<HeapObjectHeader>()->flags == HeapKind::Proxy) {
        // The key list is ROOTED and re-read per iteration: the descriptor
        // trap, the [[Get]] and the write below all allocate, and a raw list
        // would be holding from-space strings by the second key.
        Rooted<Value> keys{rtProxyOwnKeys(src.get())};
        const uint32_t keyCount = keys.get().asObject<ArrayHeader>()->length;
        for (uint32_t ki = 0; ki < keyCount; ++ki) {
            Rooted<Value> key{keys.get().asObject<ArrayHeader>()->getElem(ki)};
            if (stringTarget.get().isString() && key.get().isString() &&
                stringTargetRefuses(stringTarget.get(),
                                    rtUtf8Chars(key.get().asString<StringHeader>()))) {
                return;
            }
            // 7.3.25 step 5.a-b: an excluded key is passed over before the
            // proxy is asked anything about it.
            if (excludesKey(excluded, key)) continue;
            OwnPropertyDetail found;
            const bool present = rtProxyGetOwnProperty(src.get(), key.get(), found);
            // 7.3.25 step 5.b.ii: absent, or present and non-enumerable, and
            // the key contributes nothing — the trap's own answer, which is
            // the only reason a handler can hide a key from a spread.
            if (!present || !found.enumerable) continue;
            Rooted<Value> val{
                Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits()))};
            writeKey(target, key, val, mode);
        }
        return;
    }
    // A FUNCTION's own enumerable keys are its statics, and they do live in a
    // property table: the function's own shape. The three
    // that are not there — `prototype`, `length` and `name` — are
    // non-enumerable (10.2.4, 10.2.9, 10.2.10), so a spread would skip them
    // anyway. `Object.assign({}, fn)` and `{ ...fn }` are the same operation
    // and both used to abort the process on a perfectly ordinary receiver.
    if (srcVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        if (!src.get().asObject<FunctionHeader>()->hasOwnStatics()) return;
        for (PropertyKey name : rtOwnKeysOrdered(src.get().asObject<ObjectHeader>())) {
            if (stringTarget.get().isString() && !name.isSymbol() &&
                stringTargetRefuses(stringTarget.get(), rtUtf8Chars(name.string()))) {
                return;
            }
            if (excludes(excluded, name)) continue;
            copyProperty(target, src, name, mode);
        }
        return;
    }
    // Any other object kind whose own keys are not in a shape (an iterator, a
    // generator): 7.3.25 as written, over the object's own internal methods —
    // its [[OwnPropertyKeys]] (both halves, Reflect.ownKeys's order), each
    // key's own descriptor for enumerability, and [[Get]].
    if (!HeapKind::shapeNamesPrototype(srcVal.asObject<HeapObjectHeader>()->flags)) {
        const uint64_t call[1] = {src.get().rawBits()};
        Rooted<Value> names{Value(rtObjectGetOwnPropertyNames(0, 0, 1, call))};
        const uint64_t symCall[1] = {src.get().rawBits()};
        Rooted<Value> symbols{Value(rtObjectGetOwnPropertySymbols(0, 0, 1, symCall))};
        for (Rooted<Value>* list : {&names, &symbols}) {
            const uint32_t keyCount = list->get().asObject<ArrayHeader>()->length;
            for (uint32_t ki = 0; ki < keyCount; ++ki) {
                Rooted<Value> key{list->get().asObject<ArrayHeader>()->getElem(ki)};
                if (stringTarget.get().isString() && key.get().isString() &&
                    stringTargetRefuses(stringTarget.get(),
                                        rtUtf8Chars(key.get().asString<StringHeader>()))) {
                    return;
                }
                if (excludesKey(excluded, key)) continue;
                OwnPropertyDetail found;
                if (!rtOwnPropertyOf(src, key.get(), found) || !found.enumerable) continue;
                Rooted<Value> val{Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits()))};
                writeKey(target, key, val, mode);
            }
        }
        return;
    }
    // A typed array's elements are own enumerable properties that come AHEAD
    // of its named keys (10.4.5.7), and they live in the view's window rather
    // than in its shape — so they are copied here, index by index, before the
    // shape walk below takes the names. Each read goes through `bronze_elem_get`
    // so the element kind's conversion is the one every other read makes.
    if (srcVal.asObject<HeapObjectHeader>()->flags == TypedArrayHeader::kFlags) {
        for (uint32_t i = 0;; ++i) {
            if (i >= src.get().asObject<TypedArrayHeader>()->length) break;
            if (stringTarget.get().isString() &&
                stringTargetRefuses(stringTarget.get(), std::to_string(i))) {
                return;
            }
            Rooted<Value> key{Value::fromDouble(static_cast<double>(i))};
            if (excludesKey(excluded, key)) continue;
            Rooted<Value> val{Value(bronze_elem_get(src.get().rawBits(), key.get().rawBits()))};
            writeKey(target, key, val, mode);
        }
    }
    // Own enumerable keys of BOTH kinds: 7.3.25 CopyDataProperties takes
    // OwnPropertyKeys, not the string half of it, so `{ ...o }` and
    // `Object.assign` carry a symbol-keyed property across. That is the one
    // enumeration in the language that does.
    //
    // A String exotic object reaches here as an ordinary plain object, and its
    // synthesised index properties are NOT among the keys below — 10.4.3.3
    // puts them ahead of the shape's and bronze answers them on the property
    // path alone, which is the gap `cases/blocked/string_object_own_keys.js`
    // is waiting on. So `{ ...new String("ab") }` is `{}` where `{ ..."ab" }`
    // is two properties; closing it is that case's work and not this one's.
    for (PropertyKey name : rtOwnKeysOrdered(src.get().asObject<ObjectHeader>())) {
        // A symbol is never an own key of a String exotic object (10.4.3.3
        // reports the indices and `length`), so only a string key can collide.
        if (stringTarget.get().isString() && !name.isSymbol() &&
            stringTargetRefuses(stringTarget.get(), rtUtf8Chars(name.string()))) {
            return;
        }
        if (excludes(excluded, name)) continue;
        copyProperty(target, src, name, mode);
        // `copyProperty` reads with Get, so a source property that is an
        // accessor runs user code. Copying the next one after that threw would
        // be the runtime continuing past an exception.
    }
}

}  // namespace

extern "C" {

// `const { a, ...others } = src` — a fresh object holding every own
// enumerable property of `src` except the ones the pattern already named.
// The excluded keys arrive as an ARRAY rather than as a compile-time list
// because a computed key is not known until the pattern runs.
uint64_t bronze_object_rest(uint64_t srcBits, uint64_t excludedBits) {
    recordHelperCall("bronze_object_rest");
    Rooted<Value> src{Value(srcBits)};
    Rooted<Value> excluded{Value(excludedBits)};
    Rooted<Value> out{Value(bronze_create_object())};
    if (src.get().isUndefined() || src.get().isNull()) return out.get().rawBits();
    // The exclusions are compared as KEYS: 14.3.3.2 step 2 (and 13.15.5.6 for
    // an assignment) puts each computed key through ToPropertyKey before the
    // read and adds THAT to excludedNames, so `{ 0: v, ...rest }` and
    // `{ [1]: v, ...rest }` exclude the properties "0" and "1" the reads took.
    // The pattern's read already converted for itself; the array holds the
    // key as the pattern wrote it, so the conversion is repeated here once
    // per entry, ahead of the key walk. For a number, a boolean or a string
    // that is the same pure ToString the read did. For an OBJECT it runs its
    // `toString` a second time — a deviation the lowering cannot avoid
    // without a ToPropertyKey op of its own, and `{ [obj]: v, ...rest }` is
    // the only spelling that sees it.
    if (isArray(excluded.get())) {
        for (uint32_t i = 0;; ++i) {
            // Re-read per entry: the conversion below can allocate, and a
            // collection moves both the array and its element block.
            auto* keys = excluded.get().asObject<ArrayHeader>();
            if (i >= keys->length) break;
            const Value rawKey = keys->getElem(i);
            if (rawKey.isString() || rawKey.isSymbol()) continue;
            Rooted<Value> k{rawKey};
            // Step 1 (ToPrimitive) for an object, then step 2's ToString for
            // whatever primitive is left — two helpers because the first runs
            // user code and the second only allocates.
            Rooted<Value> prim{rtToPropertyKey(k)};
            const Value asKey = prim.get().isSymbol() ? prim.get() : rtElemKeyAsString(prim.get());
            excluded.get().asObject<ArrayHeader>()->setElem(rtHeap(), i, asKey);
        }
    }
    // The walk `{ ...src }` makes, less those keys: a string's indices, an
    // array's elements, a proxy's traps and a plain object's shape are the
    // same questions for a rest pattern as for a spread.
    copyOwnEnumerable(out, src, CopyWrite::Define, isArray(excluded.get()) ? &excluded : nullptr);
    return out.get().rawBits();
}

// A call whose argument list held a spread: the arguments were built into an
// array because their count is a runtime fact, and this unpacks it into the
// uniform convention. The copy is the RootedArgs contract in reverse — the
// vector is plain memory, and it is safe for the same reason
// `FunctionHeader::call`'s arity-adaptation vector is: the callee's prologue
// roots its parameters before it can allocate.
uint64_t bronze_dynamic_call_spread(uint64_t calleeBits, uint64_t thisBits, uint64_t argsBits) {
    recordCallSite("bronze_dynamic_call_spread", calleeBits);
    const Value argsVal(argsBits);
    const Value calleeVal(calleeBits);
    if (argsVal.isObject() && argsVal.asObject<HeapObjectHeader>()->flags == HeapKind::Array &&
        !rtArrayChainHoldsIndex(argsVal) && calleeVal.isObject() &&
        calleeVal.asObject<HeapObjectHeader>()->flags == HeapKind::Function) {
        const auto* fnHdr = calleeVal.asObject<FunctionHeader>();
        const auto* arr = argsVal.asObject<ArrayHeader>();
        const uint32_t count = arr->length;
        const bool isJs =
            !fnHdr->isNativeCode() || rtIsSelfHostedCode(reinterpret_cast<const void*>(fnHdr->code));
        if ((fnHdr->realmSlot() == 0 || fnHdr->realmSlot() == rtCurrentRealmSlot()) &&
            rtEntersWithoutScope(fnHdr) &&
            (isJs ? (fnHdr->arity <= 16) : (fnHdr->arity == 0 || count >= fnHdr->arity))) {
            if (count == 0) {
                uint64_t stackArgs[16];
                uint32_t callArgc = 0;
                if (isJs && fnHdr->arity > 0) {
                    const uint64_t undefBits = Value::fromUndefined().rawBits();
                    for (uint32_t i = 0; i < fnHdr->arity; ++i) stackArgs[i] = undefBits;
                    callArgc = fnHdr->arity;
                }
                return isJs ? rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisBits,
                                        callArgc, callArgc > 0 ? stackArgs : nullptr)
                            : fnHdr->code(fnHdr->env_record.rawBits(), thisBits, 0, nullptr);
            }
            if (count <= 16 && arr->elements.isPointer() && arr->head_offset <= arr->capacity &&
                count <= arr->capacity - arr->head_offset) {
                uint64_t stackArgs[16];
                const Value* src = arr->elementsData();
                const uint64_t holeBits = Value::fromHole().rawBits();
                const uint64_t undefBits = Value::fromUndefined().rawBits();
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t bits = src[i].rawBits();
                    stackArgs[i] = bits == holeBits ? undefBits : bits;
                }
                uint32_t callArgc = count;
                if (isJs && count < fnHdr->arity) {
                    for (uint32_t i = count; i < fnHdr->arity; ++i) stackArgs[i] = undefBits;
                    callArgc = fnHdr->arity;
                }
                return isJs ? rtEnterJs(fnHdr->code, fnHdr->env_record.rawBits(), thisBits,
                                        callArgc, stackArgs)
                            : fnHdr->code(fnHdr->env_record.rawBits(), thisBits, count, stackArgs);
            }
        }
    }
    if (!isArray(argsVal)) {
        fatal("internal: spread call arguments are not an array");
    }
    auto* args = argsVal.asObject<ArrayHeader>();
    RootedBlock block(args->length);
    for (uint32_t i = 0; i < args->length; ++i) block.set(i, args->getElem(i));
    if (!rtIsCallableValue(calleeVal)) return rtThrowNotCallable(calleeVal).rawBits();
    return bronze_dynamic_call(calleeBits, thisBits, block.count(), block.data());
}

uint64_t bronze_construct_spread(uint64_t calleeBits, uint64_t argsBits) {
    recordCallSite("bronze_construct_spread", calleeBits);
    Value argsVal(argsBits);
    if (!isArray(argsVal)) {
        fatal("internal: spread constructor arguments are not an array");
    }
    auto* args = argsVal.asObject<ArrayHeader>();
    // Rooted, unlike every other block the runtime builds, because
    // `bronze_construct` allocates the instance BEFORE it reads this — see
    // RootedBlock. A plain vector here segfaulted under `BRONZE_GC_STRESS=1` on
    // `new Pair(...[{n:1},{n:2}])`.
    RootedBlock block(args->length);
    for (uint32_t i = 0; i < args->length; ++i) block.set(i, args->getElem(i));
    return bronze_construct(calleeBits, block.count(), block.data());
}

}  // extern "C"

}  // namespace bronze::runtime
