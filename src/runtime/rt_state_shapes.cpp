// Per-thread root-shape tables, user-prototype shape memo, and ABI layout pins.
// Split from rt_state.cpp; all thread_local state is accessed through functions.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "abi/bronze_abi.h"
#include "runtime/array.h"
#include "runtime/fn.h"
#include "runtime/gc.h"
#include "runtime/namespace.h"
#include "runtime/object.h"
#include "runtime/proto_shape_table.h"
#include "runtime/proxy.h"
#include "runtime/root_remset.h"
#include "runtime/rt_builtins.h"
#include "runtime/rt_state.h"
#include "runtime/shape_cells.h"
#include "runtime/typed_array.h"
#include "runtime/value.h"

namespace bronze::runtime {

// Per-thread shape tables live behind a trivial thread_local pointer (no TLS
// destructor) so cross-TU thread_local destruction order between rt_state.cpp's
// ThreadRuntimeTeardown and rt_state_shapes.cpp can never double-free or UAF.
struct ThreadShapeTables {
    std::vector<Shape*> rootShapes;
    std::vector<Shape*> userPrototypeShapes;
    UserProtoShapeCache userProtoCache;
    RootIndexSet youngRootShapes;
    RootIndexSet youngUserPrototypeShapes;
};

static constinit thread_local ThreadShapeTables* g_shapeTables = nullptr;

static ThreadShapeTables& shapeTables() {
    if (!g_shapeTables) g_shapeTables = new ThreadShapeTables();
    return *g_shapeTables;
}

static uint64_t* prototypeSlot(Shape* root) noexcept {
    return reinterpret_cast<uint64_t*>(&root->prototype);
}

static void pushRootShape(Shape* root) {
    ThreadShapeTables& st = shapeTables();
    st.rootShapes.push_back(root);
    gcShadeEdge(root->prototype);
    if (gcHoldsYoung(root->prototype)) {
        st.youngRootShapes.add(static_cast<uint32_t>(st.rootShapes.size() - 1));
    }
    rtShapeCellsNoteShape(root);
}

static thread_local Shape* g_arrayShape = nullptr;
static thread_local Shape* g_functionShape = nullptr;
static thread_local Shape* g_proxyShape = nullptr;
static thread_local Shape* g_namespaceShape = nullptr;

void rtForEachRootShape(const std::function<void(Shape*)>& fn) {
    if (ThreadShapeTables* st = g_shapeTables) {
        for (Shape* root : st->rootShapes) fn(root);
        for (Shape* root : st->userPrototypeShapes) fn(root);
    }
    if (g_functionShape != nullptr) fn(g_functionShape);
    if (g_arrayShape != nullptr) fn(g_arrayShape);
}

Shape* rtNewRootShape(Value proto, uint32_t inlineSlots) {
    if (proto.isPointer()) (void)rtHeap();
    Shape* root = Shape::createRoot(rtArena(), proto, inlineSlots);
    pushRootShape(root);
    return root;
}

// Every root shape's prototype, strongly: they are the builtins' and are
// never dropped. A minor pass visits only the ones that may be young.
void rtVisitRootShapes(brass::gc::Tracer& t) {
    ThreadShapeTables* st = g_shapeTables;
    if (!st) return;
    auto slotAt = [st](uint32_t i) { return prototypeSlot(st->rootShapes[i]); };
    if (rtRootRemsetPass(t)) {
        st->youngRootShapes.visitMinor(t, slotAt);
        return;
    }
    for (Shape* root : st->rootShapes) t.visit(prototypeSlot(root));
}

static Shape* rootShapeForPrototype(Value proto, bool bare,
                                    uint32_t inlineSlots = Shape::kDefaultInlineSlots,
                                    bool exactInlineSlots = false);

Shape* rtRootShapeForPrototype(Value proto) {
    return rootShapeForPrototype(proto, false, Shape::kDefaultInlineSlots, false);
}

Shape* rtDefaultRootShapeForPrototype(Value proto) {
    return rootShapeForPrototype(proto, false, Shape::kDefaultInlineSlots, true);
}

Shape* rtInstanceRootShapeForPrototype(Value proto, uint32_t inlineSlots) {
    return rootShapeForPrototype(proto, false, inlineSlots, false);
}

Shape* rtBareRootShapeForPrototype(Value proto) { return rootShapeForPrototype(proto, true, 0, true); }

static Shape* rootShapeForPrototype(Value proto, bool bare, uint32_t inlineSlots, bool exactInlineSlots) {
    // Memoized, without permanently rooting user prototypes. User prototype
    // root shapes live in `g_userPrototypeShapes`, whose prototype slots a full
    // collection visits WEAKLY: a prototype stays alive while an object built
    // on its shape does (heap_trace.cpp traces it from each), and its shape
    // leaves the table once it dies.
    //
    // The caller gives the shape to an object, which may be one a marking
    // cycle has already scanned (setPrototypeOf): the prototype is reached
    // only through the shape, so it is shaded here.
    if (proto.isPointer()) (void)rtHeap();
    gcShadeEdge(proto);
    // A bare root (an array's, a function's: no inline Values) and an
    // ordinary one over the same prototype are different storage, so they
    // are memoized apart. Non-bare roots over the same prototype (whether
    // created by `Object.create(p)` or `new F()`) share ONE root shape unless
    // the caller requires exact `kDefaultInlineSlots` for internal slots.
    ThreadShapeTables& st = shapeTables();
    if (Shape* cached = st.userProtoCache.find(proto.rawBits(), bare, inlineSlots, exactInlineSlots,
                                               st.userPrototypeShapes)) {
        return cached;
    }
    Shape* root = bare ? Shape::createBareRoot(rtArena(), proto)
                       : Shape::createRoot(rtArena(), proto, inlineSlots);
    st.userPrototypeShapes.push_back(root);
    st.userProtoCache.insert(root, bare);
    if (gcHoldsYoung(root->prototype)) {
        st.youngUserPrototypeShapes.add(static_cast<uint32_t>(st.userPrototypeShapes.size() - 1));
    }
    rtShapeCellsNoteShape(root);
    return root;
}

size_t rtUserPrototypeShapeCount() {
    return g_shapeTables ? g_shapeTables->userPrototypeShapes.size() : 0;
}

// The prototype slots of the user root shapes. A minor collection holds them
// strongly (an old object built on one is not rescanned by it, so its young
// prototype has no other visit that would move it); a full collection holds
// an old prototype weakly and clears a dead one's slot to undefined, and the
// sweep below then drops that shape.
// A minor pass visits only the shapes whose prototype may be young (the
// strong visit is the one a minor needs, and an old prototype needs none).
//
// A YOUNG prototype is held strongly by a full collection too, for the same
// reason a minor holds it. The finish of an incremental cycle decides the
// young generation in place, reaching young objects from the roots, the
// dirty cards and other young objects only; an old object built on the
// shape names the prototype through the arena, behind no card (an object
// allocated old while eden is full of pinned objects, or an old object given
// a new prototype, whose card the next minor cleans). Held weakly, such a
// prototype was judged dead while that object still reached it: its slot
// was cleared and the object lost its whole chain. A young prototype that is
// in fact dead lives until it is old, as every minor collection keeps it.
void rtVisitUserPrototypeShapes(brass::gc::Tracer& t) {
    ThreadShapeTables* st = g_shapeTables;
    if (!st) return;
    st->userProtoCache.invalidate();
    auto slotAt = [st](uint32_t i) { return prototypeSlot(st->userPrototypeShapes[i]); };
    if (rtRootRemsetPass(t)) {
        st->youngUserPrototypeShapes.visitMinor(t, slotAt);
        return;
    }
    const bool full = t.purpose() == brass::gc::Tracer::Purpose::Full;
    const uint64_t cleared = Value::fromUndefined().rawBits();
    for (Shape* root : st->userPrototypeShapes) {
        auto* slot = prototypeSlot(root);
        if (full && !gcHoldsYoung(root->prototype)) t.visit_weak(slot, cleared);
        else t.visit(slot);
    }
}

void rtSweepUserPrototypeShapes() {
    if (!rtHeap().collecting_full()) return;
    ThreadShapeTables* st = g_shapeTables;
    if (!st) return;
    st->userProtoCache.invalidate();
    std::erase_if(st->userPrototypeShapes, [](Shape* root) { return root->prototype.isUndefined(); });
    // The erase shifted the indices the set holds. After a full collection
    // nothing is young and the rebuild finds the set empty; it rebuilds rather
    // than clears so that it says so itself.
    const brass::gc::Heap& gc = rtHeap().gc();
    st->youngUserPrototypeShapes.rebuild(st->userPrototypeShapes.size(), [st, &gc](size_t i) {
        return gc.holds_young(st->userPrototypeShapes[i]->prototype.rawBits());
    });
}

static thread_local Shape* g_plainObjectShape = nullptr;

Shape* rtPlainObjectShape() {
    if (!g_plainObjectShape) {
        const Value proto = rtObjectPrototype();
        if (!g_plainObjectShape) {
            Shape* shape = Shape::createRoot(rtArena(), proto);
            pushRootShape(shape);
            g_plainObjectShape = shape;
            // Published into this thread's ABI block for the inline object
            // creation fast path; shapes are arena storage, immortal and
            // non-moving, so the raw pointer never goes stale.
            bronze_tls_block_addr()->plain_shape = reinterpret_cast<uint64_t>(shape);
        }
    }
    return g_plainObjectShape;
}

Shape* rtCurrentPlainObjectShape() {
    return g_plainObjectShape;
}

// The roots of the kinds that are no plain object, one each per thread: an
// ordinary array's and an ordinary function's (bare roots over null, which
// need no registration: null is no reference), and the SENTINELS of the kinds
// no cache may record (Shape::uncacheable).

Shape* rtArrayShape() {
    if (!g_arrayShape) {
        g_arrayShape = Shape::createBareRoot(rtArena(), Value::fromNull());
        // Published for generated code's inline array allocation, as the
        // plain root is (an arena node: immortal, non-moving).
        bronze_tls_block_addr()->array_shape = reinterpret_cast<uint64_t>(g_arrayShape);
    }
    return g_arrayShape;
}

Shape* rtFunctionShape() {
    if (!g_functionShape) {
        g_functionShape = Shape::createBareRoot(rtArena(), Value::fromNull());
        bronze_tls_block_addr()->function_shape =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(g_functionShape));
    }
    return g_functionShape;
}

Shape* rtProxyShape() {
    if (!g_proxyShape) g_proxyShape = Shape::createSentinel(rtArena());
    return g_proxyShape;
}

Shape* rtNamespaceShape() {
    if (!g_namespaceShape) g_namespaceShape = Shape::createSentinel(rtArena());
    return g_namespaceShape;
}

// The sized literal roots, by capacity; the default capacity's entry is
// g_plainObjectShape. Mirrored into the TLS block's plain_shapes for the
// inline allocation of a sized literal.
static thread_local Shape* g_plainObjectShapes[Shape::kOverflowSlot + 1] = {};

Shape* rtPlainObjectShapeSized(uint32_t inlineSlots) {
    const uint32_t n = Shape::clampInlineSlots(inlineSlots);
    if (n == Shape::kDefaultInlineSlots) {
        Shape* shape = rtPlainObjectShape();
        bronze_tls_block_addr()->plain_shapes[n] = reinterpret_cast<uint64_t>(shape);
        return shape;
    }
    if (!g_plainObjectShapes[n]) {
        const Value proto = rtObjectPrototype();
        if (!g_plainObjectShapes[n]) {
            Shape* shape = Shape::createRoot(rtArena(), proto, n);
            pushRootShape(shape);
            g_plainObjectShapes[n] = shape;
            bronze_tls_block_addr()->plain_shapes[n] = reinterpret_cast<uint64_t>(shape);
        }
    }
    return g_plainObjectShapes[n];
}

bool rtIsPlainObjectRoot(const Shape* root) {
    if (root == nullptr) return false;
    if (root == g_plainObjectShape) return true;
    const uint32_t n = root->inline_slots;
    return n <= Shape::kOverflowSlot && g_plainObjectShapes[n] == root;
}

void rtRegisterRootShape(Shape* shape) {
    if (shape) pushRootShape(shape);
}

// ---- ABI pins ---------------------------------------------------------------
//
// Generated code open-codes the boxing constants and the object test of the
// inline property fast path, so every constant it uses is pinned against the
// value model here.

static_assert(Value::fromUndefined().rawBits() == BRONZE_ABI_UNDEFINED_BITS,
              "BRONZE_ABI_UNDEFINED_BITS in bronze_abi.h has drifted from the value model");
static_assert(Value::fromNull().rawBits() == BRONZE_ABI_NULL_BITS,
              "BRONZE_ABI_NULL_BITS in bronze_abi.h has drifted from the value model");
static_assert(Value::fromBool(false).rawBits() == BRONZE_ABI_FALSE_BITS,
              "BRONZE_ABI_FALSE_BITS in bronze_abi.h has drifted from the value model");
static_assert(Value::fromBool(true).rawBits() == BRONZE_ABI_TRUE_BITS,
              "BRONZE_ABI_TRUE_BITS in bronze_abi.h has drifted from the value model");
static_assert(Value::fromHole().rawBits() == BRONZE_ABI_HOLE_BITS && kTagShift == BRONZE_ABI_VALUE_TAG_SHIFT &&
              kPayloadMask == BRONZE_ABI_VALUE_PAYLOAD_MASK && kCanonicalNaNBits == BRONZE_ABI_CANONICAL_NAN_BITS &&
              kNumberMaxBits == BRONZE_ABI_NUMBER_MAX_BITS);
static_assert(static_cast<uint16_t>(Tag::Object) == BRONZE_ABI_TAG_OBJECT &&
              static_cast<uint16_t>(Tag::String) == BRONZE_ABI_TAG_STRING &&
              static_cast<uint16_t>(Tag::Symbol) == BRONZE_ABI_TAG_SYMBOL &&
              static_cast<uint16_t>(Tag::BigInt) == BRONZE_ABI_TAG_BIGINT && static_cast<uint16_t>(Tag::Int32) == BRONZE_ABI_TAG_INT32);

// The inline fast path loads HeapObjectHeader::flags (offset 2) and
// ObjectHeader::shape (offsets 8..15) from any Object-tagged pointer BEFORE
// it knows which kind of object it has, so every Object-tagged allocation
// must be at least that large. An ArrayBuffer of zero bytes is the smallest.
static_assert(sizeof(ObjectHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
static_assert(sizeof(ArrayHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
static_assert(sizeof(FunctionHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
static_assert(sizeof(TypedArrayHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
static_assert(sizeof(ArrayBufferHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
static_assert(sizeof(ProxyHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
static_assert(sizeof(ModuleNamespaceHeader) - sizeof(HeapObjectHeader) >= BRONZE_ABI_OBJ_MIN_PAYLOAD);
// Every object value begins with the shape word and the overflow block, at
// the offsets an ObjectHeader has them (heap.h carriesShape).
static_assert(offsetof(ArrayHeader, shape) == offsetof(ObjectHeader, shape) &&
              offsetof(ArrayHeader, overflow) == offsetof(ObjectHeader, overflow));
static_assert(offsetof(FunctionHeader, shape) == offsetof(ObjectHeader, shape) &&
              offsetof(FunctionHeader, overflow) == offsetof(ObjectHeader, overflow));
static_assert(offsetof(ProxyHeader, shape) == offsetof(ObjectHeader, shape) &&
              offsetof(ProxyHeader, overflow) == offsetof(ObjectHeader, overflow));
static_assert(offsetof(ModuleNamespaceHeader, shape) == offsetof(ObjectHeader, shape) &&
              offsetof(ModuleNamespaceHeader, overflow) == offsetof(ObjectHeader, overflow));


// The shape tables' half of the verification walk (root_remset.h).
std::string rtShapeTablesRemsetCheck(const brass::gc::Heap& heap) {
    ThreadShapeTables* st = g_shapeTables;
    if (!st) return {};
    RootRemsetStats& stats = rtRootRemsetStats();
    struct Table {
        const char* name;
        const std::vector<Shape*>* shapes;
        RootIndexSet* young;
    };
    const Table tables[] = {
        {"the root shapes' prototypes", &st->rootShapes, &st->youngRootShapes},
        {"the user prototype shapes' prototypes", &st->userPrototypeShapes, &st->youngUserPrototypeShapes},
    };
    for (const Table& table : tables) {
        table.young->normalize();
        for (size_t i = 0; i < table.shapes->size(); ++i) {
            const uint64_t bits = (*table.shapes)[i]->prototype.rawBits();
            ++stats.verifiedCells;
            if (heap.holds_young(bits) && !table.young->contains(static_cast<uint32_t>(i))) {
                return rtRootRemsetMissText(table.name, i, bits);
            }
        }
    }
    return {};
}

void rtTeardownThreadShapes(bool destroyTables) {
    if (ThreadShapeTables* st = g_shapeTables) {
        st->userProtoCache.invalidate();
        if (destroyTables) {
            delete st;
            g_shapeTables = nullptr;
        }
    }
    g_plainObjectShape = nullptr;
    bronze_tls_block_addr()->plain_shape = 0;
    g_arrayShape = nullptr;
    bronze_tls_block_addr()->array_shape = 0;
    bronze_tls_block_addr()->function_shape = 0;
    g_functionShape = nullptr;
    g_proxyShape = nullptr;
    g_namespaceShape = nullptr;
    for (uint32_t n = 0; n <= Shape::kOverflowSlot; ++n) {
        g_plainObjectShapes[n] = nullptr;
        bronze_tls_block_addr()->plain_shapes[n] = 0;
    }
}

}  // namespace bronze::runtime
