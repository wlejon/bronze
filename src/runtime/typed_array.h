#pragma once

#include <cstddef>
#include <cstdint>

#include "abi/bronze_abi.h"
#include "runtime/gc.h"
#include "runtime/heap.h"
#include "runtime/object.h"
#include "runtime/value.h"

namespace bronze {

// Typed arrays. The byte store and the nine views over it are one header each,
// not ten: an element kind is DATA in the view, so every path below —
// construction, the conversion on store, printing, iteration — is written once
// and reads a table.
//
// Each of the three headers here BEGINS WITH AN ORDINARY OBJECT — the shape
// word, the overflow word and the inline property slots an `ObjectHeader`
// lays out — and carries its own state after them, exactly as a Map does
// (runtime/map.h). The shape is what gives an instance a real [[Prototype]]
// (23.2.7 `%TypedArray%.prototype%`, 25.1.6 `ArrayBuffer.prototype`, 25.3.5
// `DataView.prototype`, or a subclass's), and the slots are where an expando
// lives, so `Object.getPrototypeOf`, `instanceof`, a subclass method, an
// inline cache and `Object.keys` all take the ordinary path over one. What
// stays exotic is the KIND: `HeapObjectHeader::flags` still names a view, a
// buffer and a DataView apart from a plain object, because the integer-
// indexed element access of 10.4.5 — the one path a typed array is measured
// on — is a kind check and a bounds compare and must not become a walk.

// ECMA-262 table 71's element types. The first nine are in the order the
// specification lists them and the last three are APPENDED, which is a
// deliberate divergence: `kind` is a stored field, generated code's inline
// element access switches on the NUMBER (BRONZE_ABI_TA_KIND_* below), and the
// runtime tests compare them — so inserting Float16 and the two BigInt rows
// where 23.2 puts them would silently reinterpret every view every previously
// built object file creates. The table order is the enum's, not the
// specification's, and the specification's order is not otherwise load-bearing.
enum class ElementKind : uint32_t {
    Int8 = 0,
    Uint8,
    Uint8Clamped,
    Int16,
    Uint16,
    Int32,
    Uint32,
    Float32,
    Float64,
    // IEEE 754 binary16. Not an ABI kind: generated code's inline switch names
    // only the nine above and everything else takes the helper.
    Float16,
    // The two rows whose element values are BIGINTS rather than Numbers, which
    // is the one fact that makes them different in kind and not just in width:
    // `get`/`set` below speak `double` and CANNOT carry these, so both refuse
    // them by name and the raw-bits pair is the only road to their bytes.
    BigInt64,
    BigUint64,
    Count,
};

// Do this kind's elements read and write as BigInts? 23.2.5.13 goes through
// ToBigInt rather than ToNumber for exactly these two, which is why a Number
// written into one is a TypeError instead of a truncation.
inline constexpr bool isBigIntElementKind(ElementKind kind) noexcept {
    return kind == ElementKind::BigInt64 || kind == ElementKind::BigUint64;
}

struct ElementKindInfo {
    const char* name;      // the constructor's name, which is also what inspect prints
    uint32_t bytesPerElement;
};

const ElementKindInfo& elementKindInfo(ElementKind kind) noexcept;
double toUint8Clamp(double number) noexcept;

// Each kind's element size, inline: every view method asks it, the embed
// readers twice per call, and the table above is out of line. Indexed by the
// enum; typed_array.cpp asserts it row for row against kElementKinds, so the
// two cannot drift. A kind outside it takes the table's fatal.
inline constexpr uint8_t kElementKindBytes[] = {1, 1, 1, 2, 2, 4, 4, 4, 8, 2, 8, 8};
inline uint32_t elementKindBytes(ElementKind kind) noexcept {
    const auto index = static_cast<uint32_t>(kind);
    if (index >= sizeof(kElementKindBytes)) [[unlikely]] return elementKindInfo(kind).bytesPerElement;
    return kElementKindBytes[index];
}

// The largest byte length bronze will allocate for one buffer. The view
// header's `{byteOffset, length}` pair and `{kind, constructedLength}` pair
// each share one 8-byte word that the collector's payload trace reads as a
// `Value`. Keeping lengths and byte offsets at or below 0x7FFFFFC0 (2 GiB - 64)
// keeps the top 16 bits of the upper half at or below 0x7FFF — well below the
// lowest NaN-box pointer tag (0xFFF1) and strictly below the tracking-view
// sentinel (`kAutoLength = 0x7FFFFFFF`). Buffers above `kMaxInlineByteLength`
// allocate their byte store outside the moving GC heap via ExternalStore.
//
// A request above `kMaxByteLength` is a RangeError, by name, at the constructor.
inline constexpr uint32_t kMaxByteLength = 0x7FFFFFC0u;        // 2 GiB - 64 bytes
inline constexpr uint32_t kMaxInlineByteLength = 1u << 20;     // 1 MiB

// Raw byte storage (Tag::RawBytes: the collector moves the object with its
// bytes, but never traces the BYTES as Values — the ordinary-object prefix it
// does trace, by the shape, exactly as it traces a plain object's:
// heap_trace.cpp's arm for this kind). flags == kFlags discriminates it from
// a plain object in the dynamic helpers.
struct ArrayBufferHeader {
    ObjectHeader object;
    HeapValue inlineSlots[ObjectHeader::kInlineSlots];
    uint32_t byteLength;
    uint32_t maxByteLength;
    uint32_t bufferFlags;
    // With kFlagViewsTracked, the buffer's row in the view table
    // (buffer_views.cpp); otherwise zero.
    uint32_t viewTable;
    // Zero for an ordinary buffer (bytes inline at `this + 1`), or the address
    // of a NON-MOVING host byte store (embed_typed_array.cpp's external
    // stores). The collector's memcpy carries either verbatim and both stay
    // right — an inline buffer's bytes move WITH the header and are still
    // found through `this + 1`, an external store never moves at all — which
    // is what makes this a field instead of a flag plus a fixup. Raw bits
    // rather than a pointer so the RawBytes payload scan story is unchanged:
    // the collector never reads this word as a Value.
    uint64_t externalPtrBits;

    static constexpr uint16_t kFlags = HeapKind::ArrayBuffer;

    static constexpr uint32_t kFlagResizable = 1U << 0;
    static constexpr uint32_t kFlagDetached = 1U << 1;
    // A SharedArrayBuffer (25.2). A FLAG and not a HeapKind of its own, and the
    // reason is that every difference between the two is in the API SURFACE
    // rather than in the storage: 25.2.5 gives a SAB `grow` and `growable`
    // where 25.1.6 gives an ArrayBuffer `resize`, `transfer` and `detached`,
    // and every view over either addresses the same bytes the same way. A kind
    // of its own would fork every `flags == ArrayBufferHeader::kFlags` test in
    // the runtime — the typed-array constructor, the DataView constructor, the
    // collector's raw-bytes handling — to no purpose.
    //
    // bronze runs ONE agent: there are no workers, no `postMessage` and no
    // second thread, so "shared" here names the brand and the API, and the
    // memory is shared with nobody. That is what makes 25.4's `wait` and
    // `notify` refusals rather than implementations (builtin_shared_memory.cpp).
    static constexpr uint32_t kFlagShared = 1U << 2;
    // Every view over this buffer is listed in the view table
    // (buffer_views.cpp), so a length change or a detach refreshes exactly
    // those views instead of searching the heap for them. Set at creation on
    // every buffer that can change length in place (a resizable ArrayBuffer,
    // a growable SharedArrayBuffer), and on every buffer a thread makes once
    // it has detached an untracked one (trackNewBuffer).
    static constexpr uint32_t kFlagViewsTracked = 1U << 3;

    // Zero-filled, as 25.1.3.1 AllocateArrayBuffer requires. `byte_length` is
    // the caller's business to validate; this allocates what it is asked for.
    // `shape` decides the [[Prototype]] (10.1.13 OrdinaryCreateFromConstructor
    // hands it in from NewTarget; the runtime's own allocations pass the
    // intrinsic's instance shape, rt_receivers.h), and every field of the
    // ordinary prefix is initialized here so no traced word is left holding
    // residue of recycled memory.
    static ArrayBufferHeader* create(Heap& heap, Shape* shape, uint32_t byte_length);
    static ArrayBufferHeader* createResizable(Heap& heap, Shape* shape, uint32_t byte_length,
                                              uint32_t max_byte_length);
    // 25.2.3.1 AllocateSharedArrayBuffer. The maximum is reserved up front, exactly as a resizable ArrayBuffer does, because a moving collector
    // cannot hand out a block that later moves under a view.
    // `growable` is whether a maximum was given, which one equal to the length
    // is too.
    static ArrayBufferHeader* createShared(Heap& heap, Shape* shape, uint32_t byte_length,
                                           uint32_t max_byte_length, bool growable);
    static ArrayBufferHeader* createSharedOverStore(Heap& heap, Shape* shape, void* store);
    // A header over bytes that live OUTSIDE the heap (external_store.cpp): the
    // prefix and the fields, no inline bytes, `externalPtrBits` left for the
    // caller to point at the store.
    static ArrayBufferHeader* createExternal(Heap& heap, Shape* shape, uint32_t byte_length);

    bool isResizable() const noexcept { return (bufferFlags & kFlagResizable) != 0; }
    bool isDetached() const noexcept { return (bufferFlags & kFlagDetached) != 0; }
    bool isShared() const noexcept { return (bufferFlags & kFlagShared) != 0; }
    void setDetached() noexcept {
        bufferFlags |= kFlagDetached;
        byteLength = 0;
    }

    bool isExternal() const noexcept { return externalPtrBits != 0; }

    uint8_t* data() noexcept {
        return externalPtrBits ? reinterpret_cast<uint8_t*>(externalPtrBits)
                               : reinterpret_cast<uint8_t*>(this + 1);
    }
    const uint8_t* data() const noexcept {
        return externalPtrBits ? reinterpret_cast<const uint8_t*>(externalPtrBits)
                               : reinterpret_cast<const uint8_t*>(this + 1);
    }
};

// A view over an ArrayBufferHeader (flags == kFlags). The buffer is held as a
// Value so the object scan keeps it alive AND forwards it; the data address is
// recomputed from that Value on every access, never cached across anything
// that can allocate. That is the whole of the GC design and the one rule every
// method here must keep.
struct TypedArrayHeader {
    ObjectHeader object;
    HeapValue inlineSlots[ObjectHeader::kInlineSlots];
    HeapValue buffer;
    uint32_t byteOffset;
    uint32_t length;    // in ELEMENTS, not bytes — the CURRENT window, see below
    uint32_t kind;      // ElementKind
    // The length the view was CONSTRUCTED with, or kAutoLength for a
    // length-TRACKING view (23.2.5.1 step 6: no length argument over a
    // resizable buffer). `length` above is the live window and is maintained,
    // not fixed: `transfer` and a shrinking `resize` close a stranded view by
    // setting it to 0, and a growing `resize` reopens it — to this value for
    // a fixed view, to 10.4.5.12's recomputation for a tracking one
    // (refreshLength below, driven by the post-mutation walk in
    // typed_array.cpp). Keeping the truth IN the length field is what lets
    // every bounds check — helper and inline — stay a single `index < length`
    // compare instead of consulting the buffer on each access, and it is why
    // tracking views cost codegen NOTHING: the walk is the only place that
    // knows they differ. Real values are capped at kMaxByteLength, so the
    // scanned {kind, this} word's top 16 bits stay far below a pointer tag —
    // the same arithmetic that makes the {byteOffset, length} word safe.
    uint32_t constructedLength;
    // Direct pointer to element 0 (`buffer->data() + byteOffset`, or 0 when
    // uninitialized/detached). Maintained by initialize(), refreshLength()
    // (resize/transfer/externalize), and heap_trace.cpp when GC moves an
    // inline ArrayBuffer. Raw address (top 16 bits 0), not a tagged Value.
    uint64_t dataPtr;

    static constexpr uint16_t kFlags = HeapKind::TypedArray;

    // The `constructedLength` a tracking view carries instead of a count.
    // NOT ~0u: this field is the top half of a word the collector's payload
    // scan reads as a Value, and 0xFFFFFFFF's top 16 bits are a valid pointer
    // tag — the scan would "relocate" the sentinel into an address. 0x7FFF
    // is far below the tag range, and no real length can collide because
    // kMaxByteLength caps them three orders of magnitude lower.
    static constexpr uint32_t kAutoLength = 0x7FFFFFFFu;

    // 10.4.5: does this view's [[ArrayLength]] say AUTO — recomputed from the
    // buffer's current byteLength by every resize — rather than a count?
    bool isTracking() const noexcept { return constructedLength == kAutoLength; }

    // 10.4.5.15 IsTypedArrayFixedLength: a shared buffer only grows, which
    // takes no element from a view of a length of its own.
    bool isFixedLength() const noexcept {
        if (isTracking()) return false;
        const auto* buf = buffer.asObject<const ArrayBufferHeader>();
        return !buf->isResizable() || buf->isShared();
    }

    ElementKind elementKind() const noexcept { return static_cast<ElementKind>(kind); }
    uint32_t bytesPerElement() const noexcept { return elementKindBytes(elementKind()); }
    uint32_t byteLength() const noexcept { return length * bytesPerElement(); }
    const char* kindName() const noexcept { return elementKindInfo(elementKind()).name; }

    // The first byte of this view. Valid only until the next allocation.
    uint8_t* bytes() noexcept {
        return reinterpret_cast<uint8_t*>(dataPtr);
    }
    const uint8_t* bytes() const noexcept {
        return reinterpret_cast<const uint8_t*>(dataPtr);
    }

    // 10.4.5.9 IsTypedArrayOutOfBounds: does the view's window no longer lie
    // within its buffer? For a fixed view that asks whether the CONSTRUCTED
    // window fits — from `constructedLength` and not `length`, because a
    // closed view's `length` is already 0 and would answer "in bounds". For a
    // tracking view there is no constructed window: only an offset the buffer
    // no longer reaches puts it out of bounds (10.4.5.9 step 6). `transfer`
    // zeroes the buffer's byteLength (so every non-empty view fails this
    // forever) and `resize` can shrink it out from under a view — and grow it
    // back, which restores validity, exactly as the specification's witness
    // records do. The element paths never call this — their `index < length`
    // compare is kept true by refreshLength — but the `byteOffset` getter
    // (23.2.4.4 answers +0 out of bounds) still needs the question. The u64
    // sum is not decorative: both factors can individually reach
    // kMaxByteLength.
    bool isOutOfBounds() const noexcept {
        const auto* buf = buffer.asObject<const ArrayBufferHeader>();
        if (isTracking()) return byteOffset > buf->byteLength;
        return static_cast<uint64_t>(byteOffset) +
                   static_cast<uint64_t>(constructedLength) * bytesPerElement() >
               buf->byteLength;
    }

    // Re-derive the live window after the buffer's byteLength changed: 0
    // while the view does not fit; otherwise the constructed length for a
    // fixed view and 10.4.5.12's floor((byteLength - byteOffset) / size) for
    // a tracking one. Only closeOrReopenViews (typed_array.cpp) and the view
    // table it consults (buffer_views.cpp) call this, for every view over a
    // buffer `transfer`, `resize` or `grow` just mutated.
    void refreshLength() noexcept {
        auto* buf = buffer.asObject<ArrayBufferHeader>();
        if (isOutOfBounds()) {
            length = 0;
        } else if (isTracking()) {
            length = (buf->byteLength - byteOffset) / bytesPerElement();
        } else {
            length = constructedLength;
        }
        dataPtr = buf->isDetached() ? 0 : reinterpret_cast<uint64_t>(buf->data() + byteOffset);
    }

    // Element access with the element kind's conversions. `set` performs the
    // narrowing 23.2.5.2 SetTypedArrayFromNumber requires; the caller has
    // already done ToNumber, because that can call user code and therefore
    // allocate, and this must not.
    //
    // A NUMERIC kind only. On a BigInt64/BigUint64 view both are a named fatal
    // rather than a lossy conversion: a `double` cannot carry 2^63 - 1, so any
    // path that reaches here with one is a path that has not been taught about
    // BigInt elements, and answering approximately would hide that forever.
    double get(uint32_t index) const noexcept;
    void set(uint32_t index, double value) noexcept;

    // The eight stored bytes of a 64-bit element, in host byte order. The
    // BigInt kinds' only accessor, and deliberately raw: converting to and from
    // a BigInt VALUE allocates, and nothing in this header may.
    uint64_t rawBits64(uint32_t index) const noexcept;
    void setRawBits64(uint32_t index, uint64_t bits) noexcept;

    // A view over a fresh zero-filled buffer of `length` elements. Both shapes
    // decide a [[Prototype]]: the view's, and the buffer's — the buffer is an
    // object of its own and `view.buffer` hands it to the program.
    static TypedArrayHeader* create(Heap& heap, Shape* shape, Shape* bufferShape,
                                    ElementKind kind, uint32_t length);
    // A view over an EXISTING buffer. The buffer arrives through a root
    // because allocating the view can move it; the offset and length are the
    // caller's to validate (23.2.5.1 has the whole ladder). `tracking` makes
    // a length-TRACKING view: `length` is still the live window as of now —
    // the caller computes 10.4.5.12's answer — but `constructedLength`
    // becomes kAutoLength, so every later resize recomputes it.
    static TypedArrayHeader* createOverBuffer(Heap& heap, Shape* shape, ElementKind kind,
                                              Rooted<Value>& buffer_val, uint32_t byteOffset,
                                              uint32_t length, bool tracking = false);
    // A view with NO buffer yet — every field of the prefix and the window
    // initialized, `buffer` undefined, `length` 0 — for 10.1.13's allocate-
    // then-initialize order: `new (class extends Float32Array)(n)` allocates
    // the receiver before any constructor body runs, and 23.2.5.1's body then
    // fills it through `initialize`. A view in this state is never handed to
    // a program (the construction that made it either finishes it or throws),
    // and every path that could meet one asks `buffer.isObject()` first.
    static TypedArrayHeader* createUninitialized(Heap& heap, Shape* shape, ElementKind kind);
    // 23.2.5.1's steps 4-7 on a view `createUninitialized` made: point it at
    // `buffer_val` with the window given. No allocation.
    void initialize(Rooted<Value>& buffer_val, uint32_t byteOffset, uint32_t length,
                    bool tracking) noexcept;
};

// The runtime's element helpers read these offsets through the struct; the
// ABI header carries them so the layout is pinned where every other heap
// layout is, and so a host reading a view's bytes (embed.h) has one place to
// learn it from.
// The inline `length` read compares a view's shape word where a plain
// object's is (the ordinary-object prefix).
static_assert(offsetof(TypedArrayHeader, object) == 0);
static_assert(offsetof(TypedArrayHeader, buffer) == BRONZE_ABI_TA_BUFFER_OFFSET);
static_assert(offsetof(TypedArrayHeader, byteOffset) == BRONZE_ABI_TA_BYTEOFFSET_OFFSET);
static_assert(offsetof(TypedArrayHeader, length) == BRONZE_ABI_TA_LENGTH_OFFSET);
static_assert(offsetof(TypedArrayHeader, kind) == BRONZE_ABI_TA_KIND_OFFSET);
static_assert(offsetof(TypedArrayHeader, dataPtr) == BRONZE_ABI_TA_DATAPTR_OFFSET);
static_assert(sizeof(ArrayBufferHeader) == BRONZE_ABI_BUF_DATA_OFFSET);
static_assert(static_cast<uint32_t>(ElementKind::Int8) == BRONZE_ABI_TA_KIND_INT8);
static_assert(static_cast<uint32_t>(ElementKind::Uint8) == BRONZE_ABI_TA_KIND_UINT8);
static_assert(static_cast<uint32_t>(ElementKind::Uint8Clamped) == BRONZE_ABI_TA_KIND_UINT8CLAMPED);
static_assert(static_cast<uint32_t>(ElementKind::Int16) == BRONZE_ABI_TA_KIND_INT16);
static_assert(static_cast<uint32_t>(ElementKind::Uint16) == BRONZE_ABI_TA_KIND_UINT16);
static_assert(static_cast<uint32_t>(ElementKind::Int32) == BRONZE_ABI_TA_KIND_INT32);
static_assert(static_cast<uint32_t>(ElementKind::Uint32) == BRONZE_ABI_TA_KIND_UINT32);
static_assert(static_cast<uint32_t>(ElementKind::Float32) == BRONZE_ABI_TA_KIND_FLOAT32);
static_assert(static_cast<uint32_t>(ElementKind::Float64) == BRONZE_ABI_TA_KIND_FLOAT64);
static_assert(static_cast<uint32_t>(ElementKind::BigInt64) == BRONZE_ABI_TA_KIND_BIGINT64);
static_assert(static_cast<uint32_t>(ElementKind::BigUint64) == BRONZE_ABI_TA_KIND_BIGINT64 + 1,
              "the dynamic-store fast path discards out-of-bounds Number stores for every kind "
              "below BIGINT64 and takes the helper at or above it (the ToBigInt throw), so the "
              "two BigInt kinds must be the enum's LAST rows");
static_assert(offsetof(ArrayBufferHeader, externalPtrBits) == BRONZE_ABI_BUF_EXTPTR_OFFSET,
              "the inline element paths load the external-storage word from this offset");
static_assert(sizeof(ArrayBufferHeader) == BRONZE_ABI_BUF_DATA_OFFSET,
              "data() is `this + 1` when externalPtrBits is zero, so an ordinary buffer's "
              "bytes begin at sizeof(ArrayBufferHeader)");

// Close every view a buffer mutation stranded and reopen every view it
// re-admitted: refreshLength on each live TypedArrayHeader over `buffer_val`.
// Called by `transfer`, `transferToFixedLength` and `resize` AFTER the
// buffer's byteLength changed — the cold end of the bargain that keeps every
// element bounds check a single compare. A tracked buffer's views come from
// the view table; any other buffer's (only a detach reaches here for one,
// once in its life) from a walk of the heap, after which the thread tracks
// every buffer it makes (trackNewBuffersFromNowOn), so a program that keeps
// detaching walks once, not once a detach.
void closeOrReopenViews(Heap& heap, Rooted<Value>& buffer_val);

// The view table (buffer_views.cpp). `trackBufferViews` gives a buffer a row
// and sets kFlagViewsTracked (once; a tracked buffer keeps its row);
// `trackNewBuffer` does so for a buffer just made when this thread tracks new
// buffers, which `trackNewBuffersFromNowOn` turns on for good;
// `registerBufferView` adds a view to its buffer's row when the buffer is
// tracked (a no-op otherwise); `refreshTrackedViews` runs refreshLength over a
// tracked buffer's live views and answers false for an untracked buffer. None
// of them allocates on the bronze heap: the rows live off-heap and the
// collector visits them weakly, so a row neither keeps its buffer nor its
// views alive.
void trackBufferViews(Heap& heap, ArrayBufferHeader* buf);
void trackNewBuffer(Heap& heap, ArrayBufferHeader* buf);
void trackNewBuffersFromNowOn();
void registerBufferView(TypedArrayHeader* view);
bool refreshTrackedViews(ArrayBufferHeader* buf);

// ECMA-262 25.3's DataView. A second view over the same `ArrayBufferHeader`,
// and deliberately not a tenth ElementKind: an element kind fixes a width and a
// byte order for every access, and this object's whole purpose is that
// `getFloat32(1, true)` fixes neither. So it carries no `kind` at all — the
// type is a parameter of each ACCESS, which is why the sixteen accessors are
// where the widths live and the header holds only the window.
//
// The GC rule is TypedArrayHeader's, unchanged and just as absolute: the buffer
// is a `Value` so the generic payload scan forwards it, and the data address is
// recomputed from that `Value` on every access, never cached across anything
// that can allocate.
//
// The layout obeys kMaxByteLength for the same reason the view above does.
// `{byteOffset, byteLength}` share the one 8-byte word the collector reads as a
// `Value`, and on a little-endian host `byteLength` is its top half — so the
// tag `forward_value` would test is `byteLength >> 16`. A byteLength at or
// above 0xFFF1_0000 would present a valid pointer tag and be "relocated",
// overwriting the window's length with an address. The cap is three orders of
// magnitude below that, and it binds here because a DataView can only ever be
// built over a buffer the cap already admitted. There is no further word to
// worry about: the two fields fill theirs, so no padding is left holding
// whatever the allocator last wrote there.
struct DataViewHeader {
    ObjectHeader object;
    HeapValue inlineSlots[ObjectHeader::kInlineSlots];
    HeapValue buffer;
    uint32_t byteOffset;
    uint32_t byteLength;

    static constexpr uint16_t kFlags = HeapKind::DataView;

    // The `byteLength` an auto-length view carries instead of a count
    // (25.3.2.1: no length argument over a resizable buffer). The value is
    // TypedArrayHeader::kAutoLength's, for the same reason: this field is the
    // top half of a scanned word, so the sentinel's top 16 bits must stay
    // below the pointer-tag range, and kMaxByteLength keeps real lengths from
    // ever colliding with it. Unlike a typed array's, nothing maintains this
    // view's window — every access is already a helper call, so
    // trackedByteLength() below just asks the buffer.
    static constexpr uint32_t kAutoByteLength = 0x7FFFFFFFu;

    bool isAutoLength() const noexcept { return byteLength == kAutoByteLength; }

    // 25.3.1's GetViewByteLength: the stored count for a fixed window, the
    // rest of the buffer as it is NOW for an auto-length one. Only meaningful
    // when !isOutOfBounds() — callers ask that first, as the accessors must
    // anyway (25.3.1.1 step 6).
    uint32_t trackedByteLength() const noexcept {
        if (!isAutoLength()) return byteLength;
        return buffer.asObject<const ArrayBufferHeader>()->byteLength - byteOffset;
    }

    // The first byte of this view. Valid only until the next allocation.
    uint8_t* bytes() noexcept {
        return buffer.asObject<ArrayBufferHeader>()->data() + byteOffset;
    }
    const uint8_t* bytes() const noexcept {
        return buffer.asObject<const ArrayBufferHeader>()->data() + byteOffset;
    }

    // 25.3.1's IsViewOutOfBounds: the window no longer lies within its buffer.
    // Unlike a typed array's — whose maintained `length` answers most of the
    // questions — this is asked on EVERY DataView access, because every access
    // is already a helper call and a detached or shrunk-away window is a
    // TypeError here (25.3.1.1 step 6), not a discarded read of stale bytes.
    // The detached test is not redundant with the arithmetic: `setDetached`
    // zeroes the buffer's byteLength, which the sum catches for every
    // non-empty window, but a zero-length view at offset 0 still passes it and
    // 25.1.3.4 says detached means out of bounds regardless.
    bool isOutOfBounds() const noexcept {
        const auto* buf = buffer.asObject<const ArrayBufferHeader>();
        if (buf->isDetached()) return true;
        if (isAutoLength()) return byteOffset > buf->byteLength;
        return static_cast<uint64_t>(byteOffset) + byteLength > buf->byteLength;
    }

    // The buffer arrives through a root because allocating the view can move
    // it; the offset and length are the caller's to validate (25.3.2.1 has the
    // whole ladder). `shape` decides the [[Prototype]], as a typed array's does.
    static DataViewHeader* create(Heap& heap, Shape* shape, Rooted<Value>& buffer_val,
                                  uint32_t byteOffset, uint32_t byteLength);
    // The allocate-then-initialize pair, on TypedArrayHeader's terms: 25.3.2.1
    // step 9 creates the object from NewTarget before the window is written.
    static DataViewHeader* createUninitialized(Heap& heap, Shape* shape);
    void initialize(Rooted<Value>& buffer_val, uint32_t byteOffset, uint32_t byteLength) noexcept;
};

static_assert(sizeof(DataViewHeader) == sizeof(ObjectHeader) +
                                            ObjectHeader::kInlineSlots * sizeof(Value) + 16,
              "a DataView is the ordinary prefix, a buffer Value and ONE scanned {byteOffset, "
              "byteLength} word; a further payload word would be scanned as a Value too");
static_assert(offsetof(DataViewHeader, buffer) == BRONZE_ABI_TA_BUFFER_OFFSET,
              "DataViewHeader::buffer must share TypedArrayHeader::buffer offset");
static_assert(offsetof(DataViewHeader, byteOffset) == BRONZE_ABI_TA_BYTEOFFSET_OFFSET,
              "DataViewHeader::byteOffset must share TypedArrayHeader::byteOffset offset");
static_assert(offsetof(DataViewHeader, byteLength) == BRONZE_ABI_TA_LENGTH_OFFSET,
              "DataViewHeader::byteLength must share TypedArrayHeader::length offset");
static_assert(offsetof(ArrayBufferHeader, bufferFlags) == 64 &&
                  ArrayBufferHeader::kFlagResizable == 1U && ArrayBufferHeader::kFlagDetached == 2U,
              "ArrayBufferHeader::bufferFlags layout must match il_abi.h kBronzeBufFlagsOffset");

// The narrowing conversions of 7.1.6..7.1.11, exposed because construction
// from another typed array converts element by element without materialising
// a view. `value` has already been through ToNumber.
double convertForStore(ElementKind kind, double value) noexcept;

// True when `srcKind` and `dstKind` have identical stored byte representations
// for every element value `srcKind` can hold, so copying elements from `srcKind`
// to `dstKind` is a raw byte copy.
bool sameRawTypedArrayEncoding(ElementKind dstKind, ElementKind srcKind) noexcept;

// Bulk-copy `count` elements from `srcBytes` (`srcKind`) into `dstBytes`
// (`dstKind`), using `memmove` when the stored representations match and tight
// typed loops otherwise. Caller must ensure non-overlapping buffers when
// `sameRawTypedArrayEncoding(dstKind, srcKind)` is false.
void copyTypedArrayElements(uint8_t* dstBytes, ElementKind dstKind, const uint8_t* srcBytes,
                            ElementKind srcKind, uint32_t count) noexcept;

// IEEE 754 binary16, both directions, exposed because `Math.f16round` (21.3.2.26)
// is the round trip and nothing else about it is Math's business.
//
// The store direction rounds to nearest with ties to EVEN, which 6.1.6.1 makes
// the rule for every float element type, and it is computed from the double
// rather than through a `float` — a double-rounding through binary32 gives the
// wrong answer for values near a binary16 tie. A NaN stores as 0x7E00, the
// canonical quiet half, so two different input NaNs cannot be told apart by
// reading the bytes back.
uint16_t doubleToFloat16Bits(double value) noexcept;
double float16BitsToDouble(uint16_t bits) noexcept;

}  // namespace bronze
