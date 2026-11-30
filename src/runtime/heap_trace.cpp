// How brass's collector finds the references in a bronze object: the object
// layouts bronze registers (heap.h, GcLayout) and their trace functions.
//
// Every bronze Value is NaN-boxed, and the heap's reference tags are exactly
// the pointer tags (Object, String, Symbol, BigInt), so a trace can visit any
// word that holds a Value: a number, a boolean, a raw host pointer (top 16
// bits zero) or a packed small-integer pair is not a reference and the
// collector leaves it alone. What a trace must NOT visit is a word that is not
// a Value and could carry a pointer tag: an ArrayBuffer's bytes, which are
// arbitrary. The shape pointer is skipped because the prototype behind it is
// traced separately.

#include "runtime/heap_trace.h"

#include <algorithm>
#include <brass/runtime/coroutine.hpp>

#include "runtime/array.h"
#include "runtime/fn.h"
#include "runtime/object.h"
#include "runtime/profile.h"
#include "runtime/rt_state.h"
#include "runtime/shape.h"
#include "runtime/typed_array.h"

namespace bronze::gc_detail {

namespace {

using brass::gc::Tracer;

// Words of the ordinary-object prefix: the header, the shape, the overflow
// reference and the inline property slots.
constexpr size_t kPrefixWords = sizeof(ObjectHeader) / sizeof(Value) + ObjectHeader::kInlineSlots;
// The first word after the shape pointer.
constexpr size_t kFirstValueWord = 2;
static_assert(offsetof(ObjectHeader, shape) == 8 && offsetof(ObjectHeader, overflow) == 16);
static_assert(offsetof(ArrayHeader, overflow) == 16 && offsetof(ArrayHeader, elements) == 40);
static_assert(offsetof(FunctionHeader, overflow) == 16);
static_assert(offsetof(FunctionHeader, env_record) == 32);
static_assert(offsetof(FunctionHeader, prototype) == 48);
static_assert(offsetof(FunctionHeader, parent) == 80);
static_assert(sizeof(FunctionHeader) == 88);
static_assert(offsetof(TypedArrayHeader, buffer) == 7 * sizeof(Value));

// An object's shape decides its [[Prototype]], which lives on the ROOT shape
// in the non-moving arena. A full collection keeps a prototype alive for as
// long as an object built on it is, by tracing it from every such object.
// A minor collection visits every root shape's prototype from rt_state.cpp's
// root source instead (an old instance is not rescanned by one), and
// verification checks only heap slots.
//
// A DICTIONARY object's keys are reached the same way: the table hangs off the
// object's private shape, off the heap, and a string key there is an old one
// (ObjectHeader::dictKeyToStore), alive for as long as its entry is. Old keys
// are never moved and a minor collection decides nothing old, so only a full
// collection visits them; the table belongs to this one object, so no other
// trace reads it at the same time. A key stored while a marking cycle is open
// is shaded where it is stored.
void traceShapePrototype(const uint64_t* words, Tracer& t) {
    if (t.purpose() != Tracer::Purpose::Full) return;
    auto* shape = reinterpret_cast<Shape*>(static_cast<uintptr_t>(words[1]));
    if (!shape || !shape->root) return;
    t.visit(reinterpret_cast<uint64_t*>(&shape->root->prototype));
    if (Dictionary* d = shape->dict) {
        for (DictEntry& e : d->entries) t.visit_address(e.key.traceSlot());
    }
}

void traceDynamicModuleFromWord(uint64_t bits, Tracer& t) {
    const Value v(bits);
    if (!v.isObject()) return;
    const auto target = reinterpret_cast<uintptr_t>(v.asObject<void>());
    if (!target || isBronzeLayout(brass::gc::header_of(target)->layout)) return;
    const auto* frame = reinterpret_cast<const brass::runtime::BrassCoroFrame*>(target);
    if (frame->is_done) return;
    const void* token = nullptr;
    if (const auto* body = brass::runtime::coro_body(frame)) {
        token = body->table.load(std::memory_order_acquire);
    } else {
        token = frame->fn_ptr;
    }
    if (token) runtime::rtTraceDynamicModuleToken(token, t);
}

// The words of the object that hold Values, as [first, end).
struct ValueWords {
    size_t first;
    size_t end;
    bool shaped;
};

ValueWords valueWordsOf(uintptr_t payload, size_t payload_bytes) {
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(payload);
    const size_t words = std::min<size_t>(h->size, payload_bytes) / sizeof(Value);
    if (h->tag == static_cast<uint16_t>(Tag::RawBytes)) {
        // An ArrayBuffer's ordinary-object prefix, and nothing after it: its
        // lengths, flags, external pointer and bytes are not Values.
        if (h->flags != HeapKind::ArrayBuffer) return {0, 0, false};
        return {kFirstValueWord, std::min(words, kPrefixWords), true};
    }
    // The one string that is a Cell is a view (string.h): its buffer follows
    // the length and flags.
    if (h->tag == static_cast<uint16_t>(Tag::String)) return {2, words, false};
    if (h->tag != static_cast<uint16_t>(Tag::Object)) return {0, 0, false};
    if (h->flags == HeapKind::NumberBlock) return {0, 0, false};
    if (h->flags == HeapKind::TypedArray) return {kFirstValueWord, std::min<size_t>(words, 8), true};
    // Every object value begins with the shape word and the overflow block
    // (heap.h carriesShape); every word after the shape pointer is a Value or
    // a word no pointer tag can spell — a typed array's or an array's packed
    // length words are small integers, a function's code, instance shape and
    // name pointers are raw addresses with a zero top half.
    if (HeapKind::carriesShape(h->flags)) return {kFirstValueWord, words, true};
    // Everything else — an environment, an iterator record, a slot block, a
    // value block — is a Value in every word after the header.
    return {1, words, false};
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline void visitFunctionValues(uint64_t* w, size_t words, Tracer& t) {
    const uint64_t undef = Value::fromUndefined().rawBits();
    if (words > 2 && w[2] != undef) t.visit(w + 2);
    if (words > 4 && w[4] != undef) t.visit(w + 4);
    if (words > 6 && w[6] != undef) t.visit(w + 6);
    if (words > 10 && w[10] != undef) t.visit(w + 10);
    if (words > 11) t.visit_run(w + 11, words - 11);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline void visitTypedArrayBufferSlot(uint64_t* w, Tracer& t) {
    auto* ta = reinterpret_cast<TypedArrayHeader*>(w);
    const uint64_t oldBits = w[7];
    t.visit(w + 7);
    const uint64_t newBits = w[7];
    if (newBits != oldBits && Value(oldBits).isObject() && Value(newBits).isObject()) {
        const uintptr_t oldBuf = reinterpret_cast<uintptr_t>(Value(oldBits).asObject<void>());
        const uintptr_t newBuf = reinterpret_cast<uintptr_t>(Value(newBits).asObject<void>());
        if (ta->dataPtr == oldBuf + BRONZE_ABI_BUF_DATA_OFFSET + ta->byteOffset) {
            ta->dataPtr = newBuf + BRONZE_ABI_BUF_DATA_OFFSET + ta->byteOffset;
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline void visitTypedArrayValues(uint64_t* w, Tracer& t) {
    // Words 2..6: overflow + 4 inline slots. Word 7: buffer Value.
    // Words 8..10 ({byteOffset, length}, {kind, constructedLength}, dataPtr) are raw non-Values.
    t.visit_run(w + 2, 5);
    visitTypedArrayBufferSlot(w, t);
}

// A full collection's trace of a Cell: its Values, and what only a full
// collection follows (a dynamic module's token, the shape's prototype).
BRONZE_NOINLINE void traceCellFull(uintptr_t payload, size_t payload_bytes, Tracer& t) {
    auto* w = reinterpret_cast<uint64_t*>(payload);
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(w);
    if (!runtime::rtHasDynamicModules()) [[likely]] {
        if (h->tag == static_cast<uint16_t>(Tag::Object)) [[likely]] {
            const uint16_t flags = h->flags;
            if (flags == HeapKind::Plain) [[likely]] {
                const size_t words = std::min<size_t>(h->size, payload_bytes) / sizeof(Value);
                if (words > 2) t.visit_run(w + 2, words - 2);
                traceShapePrototype(w, t);
                return;
            }
            if (flags == HeapKind::NumberBlock) return;
            const size_t words = std::min<size_t>(h->size, payload_bytes) / sizeof(Value);
            if (flags == HeapKind::ValueBlock || flags == HeapKind::SlotBlock) {
                if (words > 1) t.visit_run(w + 1, words - 1);
                return;
            }
            if (flags == HeapKind::Array) {
                if (words > 2 && w[2] != Value::fromUndefined().rawBits()) t.visit(w + 2);
                if (words > 5) t.visit(w + 5);
                traceShapePrototype(w, t);
                return;
            }
            if (flags == HeapKind::Function) {
                visitFunctionValues(w, words, t);
                traceShapePrototype(w, t);
                return;
            }
            if (flags == HeapKind::TypedArray) {
                visitTypedArrayValues(w, t);
                traceShapePrototype(w, t);
                return;
            }
        }
    }
    const ValueWords v = valueWordsOf(payload, payload_bytes);
    if (runtime::rtHasDynamicModules()) {
        if (h->tag == static_cast<uint16_t>(Tag::Object) && h->flags == HeapKind::Function) {
            const auto* fn = reinterpret_cast<const FunctionHeader*>(w);
            if (fn->code) {
                runtime::rtTraceDynamicModuleToken(reinterpret_cast<const void*>(fn->code), t);
            }
        }
        for (size_t i = v.first; i < v.end; ++i) traceDynamicModuleFromWord(w[i], t);
    }
    if (v.first < v.end) {
        if (h->tag == static_cast<uint16_t>(Tag::Object) && h->flags == HeapKind::Function) {
            visitFunctionValues(w, v.end, t);
        } else if (h->tag == static_cast<uint16_t>(Tag::Object) && h->flags == HeapKind::TypedArray) {
            visitTypedArrayValues(w, t);
        } else {
            t.visit_run(w + v.first, v.end - v.first);
        }
    }
    if (v.shaped) traceShapePrototype(w, t);
}

BRONZE_NOINLINE void traceCellSlow(uintptr_t payload, size_t payload_bytes, Tracer& t) {
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(payload);
    if (h->tag == static_cast<uint16_t>(Tag::Object) && h->flags == HeapKind::TypedArray) {
        visitTypedArrayValues(reinterpret_cast<uint64_t*>(payload), t);
        return;
    }
    const ValueWords v = valueWordsOf(payload, payload_bytes);
    if (v.first < v.end) t.visit_run(reinterpret_cast<uint64_t*>(payload) + v.first, v.end - v.first);
}

void traceCell(uintptr_t payload, size_t payload_bytes, Tracer& t) {
    if (t.purpose() == Tracer::Purpose::Full) [[unlikely]] {
        return traceCellFull(payload, payload_bytes, t);
    }
    auto* w = reinterpret_cast<uint64_t*>(payload);
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(payload);
    if (h->tag == static_cast<uint16_t>(Tag::Object)) [[likely]] {
        const uint16_t flags = h->flags;
        if (flags == HeapKind::Plain) [[likely]] {
            const size_t words = std::min<size_t>(h->size, payload_bytes) / sizeof(Value);
            if (words > 2) t.visit_run(w + 2, words - 2);
            return;
        }
        if (flags == HeapKind::NumberBlock) return;
        const size_t words = std::min<size_t>(h->size, payload_bytes) / sizeof(Value);
        if (flags == HeapKind::ValueBlock || flags == HeapKind::SlotBlock) {
            if (words > 1) t.visit_run(w + 1, words - 1);
            return;
        }
        if (flags == HeapKind::Array) {
            if (words > 2 && w[2] != Value::fromUndefined().rawBits()) t.visit(w + 2);
            if (words > 5) t.visit(w + 5);
            return;
        }
        if (flags == HeapKind::Function) {
            visitFunctionValues(w, words, t);
            return;
        }
        if (flags == HeapKind::TypedArray) {
            visitTypedArrayValues(w, t);
            return;
        }
    }
    return traceCellSlow(payload, payload_bytes, t);
}

// The Value words of a Cell in payload bytes [begin, end): what a minor
// collection rescans for one dirty card of a large object (an array's
// elements, a big slot block), and one slice of a large object a parallel
// full collection splits between threads. The range holding offset 0 also
// carries the shape's prototype, which traceShapePrototype visits only in a
// full collection.
void traceCellRange(uintptr_t payload, size_t payload_bytes, size_t begin, size_t end, Tracer& t) {
    auto* w = reinterpret_cast<uint64_t*>(payload);
    const ValueWords v = valueWordsOf(payload, payload_bytes);
    const size_t first = std::max(v.first, begin / sizeof(Value));
    const size_t last = std::min(v.end, (end + sizeof(Value) - 1) / sizeof(Value));
    const bool traceDyn =
        (t.purpose() == Tracer::Purpose::Full) && runtime::rtHasDynamicModules();
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(payload);
    if (traceDyn && begin == 0) {
        if (h->tag == static_cast<uint16_t>(Tag::Object) && h->flags == HeapKind::Function) {
            const auto* fn = reinterpret_cast<const FunctionHeader*>(payload);
            if (fn->code) {
                runtime::rtTraceDynamicModuleToken(reinterpret_cast<const void*>(fn->code), t);
            }
        }
    }
    if (traceDyn) {
        for (size_t i = first; i < last; ++i) traceDynamicModuleFromWord(w[i], t);
    }
    if (first < last) {
        if (h->tag == static_cast<uint16_t>(Tag::Object) && h->flags == HeapKind::TypedArray) {
            const size_t prefixEnd = std::min<size_t>(last, 7);
            if (first < prefixEnd) t.visit_run(w + first, prefixEnd - first);
            if (first <= 7 && 7 < last) visitTypedArrayBufferSlot(w, t);
        } else {
            t.visit_run(w + first, last - first);
        }
    }
    if (v.shaped && begin == 0) traceShapePrototype(w, t);
}

// A WeakRef: an ordinary object whose last internal slot is its target.
void traceWeakLast(uintptr_t payload, size_t payload_bytes, Tracer& t) {
    auto* w = reinterpret_cast<uint64_t*>(payload);
    const ValueWords v = valueWordsOf(payload, payload_bytes);
    if (v.end <= v.first) return;
    for (size_t i = v.first; i + 1 < v.end; ++i) t.visit(w + i);
    t.visit_weak(w + v.end - 1, Value::fromUndefined().rawBits());
    if (v.shaped) traceShapePrototype(w, t);
}

// A WeakMap's or WeakSet's entry table: (key, value) pairs after the header.
// A tombstone's key is the Hole, which is not a reference and so counts as
// alive; its value is undefined. A pair whose key dies becomes one.
void traceEphemerons(uintptr_t payload, size_t payload_bytes, Tracer& t) {
    auto* w = reinterpret_cast<uint64_t*>(payload);
    const auto* h = reinterpret_cast<const HeapObjectHeader*>(payload);
    const size_t words = std::min<size_t>(h->size, payload_bytes) / sizeof(Value);
    const uint64_t hole = Value::fromHole().rawBits();
    const uint64_t undefined = Value::fromUndefined().rawBits();
    for (size_t i = 1; i + 1 < words; i += 2) {
        if (w[i] == hole) continue;
        t.visit_ephemeron(w + i, w + i + 1, hole, undefined);
    }
}

brass::gc::LayoutId registerCustom(brass::gc::TraceFn fn, const char* name,
                                   brass::gc::TraceRangeFn range = nullptr) {
    brass::gc::LayoutDescriptor d;
    d.kind = brass::gc::LayoutKind::Custom;
    d.trace = fn;
    d.trace_range = range;
    d.type_tag = 0xB50E;
    d.name = name;
    return brass::gc::register_layout(d);
}

}  // namespace

const LayoutIds& layoutIds() {
    static const LayoutIds ids = [] {
        LayoutIds out;
        out.cell = registerCustom(&traceCell, "bronze.cell", &traceCellRange);
        out.weakLast = registerCustom(&traceWeakLast, "bronze.weak_last");
        out.ephemerons = registerCustom(&traceEphemerons, "bronze.ephemerons");
        brass::gc::LayoutDescriptor leaf;
        leaf.kind = brass::gc::LayoutKind::Leaf;
        leaf.type_tag = 0xB50E;
        leaf.name = "bronze.leaf";
        out.leaf = brass::gc::register_layout(leaf);
        brass::gc::LayoutDescriptor memento;
        memento.kind = brass::gc::LayoutKind::Leaf;
        memento.type_tag = 0xB50F;
        memento.name = "bronze.memento";
        out.memento = brass::gc::register_layout(memento);
        return out;
    }();
    return ids;
}

bool isBronzeLayout(brass::gc::LayoutId id) {
    const LayoutIds& ids = layoutIds();
    return id == ids.cell || id == ids.leaf || id == ids.weakLast || id == ids.ephemerons;
}

}  // namespace bronze::gc_detail
