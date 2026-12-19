#include "il_alloc_lowering.h"
#include "abi/bronze_abi.h"
#include <brass/mir/module.hpp>
#include <string>

namespace il2mir {

// The bronze thread-local block: through the pinned register when the module
// has one, otherwise the helper call.
static Value* bronze_tls_addr(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    if (mod && mod->pinned_tls_register()) {
        return b.build_pinned_tls_read();
    }
    return b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

// The capacity a literal asks for: 0 (the default root) unless it is more
// than the default, capped at the overflow split.
static uint32_t literal_inline_slots(uint32_t want) {
    if (want <= BRONZE_ABI_OBJ_INLINE_SLOTS) return 0;
    return want > BRONZE_ABI_OBJ_OVERFLOW_SLOT ? BRONZE_ABI_OBJ_OVERFLOW_SLOT : want;
}

static Value* create_object_call(Builder& b, uint32_t inline_slots) {
    if (inline_slots == 0) return b.build_call("bronze_create_object", Type::i64(), {});
    return b.build_call("bronze_create_object_sized", Type::i64(),
                        {b.build_iconst_i32(static_cast<int32_t>(inline_slots))});
}

Value* AllocLoweringHelper::lower_create_object(Builder& b, uint32_t inline_slots) {
    inline_slots = literal_inline_slots(inline_slots);
    if (!enable_tlab_) return create_object_call(b, inline_slots);
    return lower_create_object_bronze(b, inline_slots);
}

Value* AllocLoweringHelper::lower_create_array(Builder& b, Value* size_val, uint32_t param_count) {
    if (!enable_tlab_ || param_count > 8) {
        return b.build_call("bronze_create_array", Type::i64(), {size_val});
    }
    return lower_create_array_bronze(b, size_val, param_count);
}

Value* AllocLoweringHelper::lower_env_create(Builder& b, Value* parent_val, Value* size_val, uint32_t param_count) {
    if (!enable_tlab_ || param_count > 32) {
        return b.build_call("bronze_env_create", Type::i64(), {parent_val, size_val});
    }
    return lower_env_create_bronze(b, parent_val, size_val, param_count);
}

// -----------------------------------------------------------------------------
// Bronze Heap & TLAB ABI Constants & Static Invariants
// Verified against bronze_abi.h and bronze_abi_tls.h conventions
// -----------------------------------------------------------------------------
namespace bronze_heap_abi {

// Thread-local allocation buffer offsets in bronze_tls_block (bronze_abi_tls.h)
constexpr int32_t TLS_ALLOC_CURSOR_OFF = BRONZE_TLS_ALLOC_CURSOR_OFF;
constexpr int32_t TLS_ALLOC_LIMIT_OFF  = BRONZE_TLS_ALLOC_LIMIT_OFF;
constexpr int32_t TLS_PLAIN_SHAPE_OFF  = BRONZE_TLS_PLAIN_SHAPE_OFF;
constexpr int32_t TLS_GC_CELL_HEADER_OFF = BRONZE_TLS_GC_CELL_HEADER_OFF;

// The collector's object header, one word before every bronze header.
constexpr size_t GC_HDR_BYTES = 8;

// Allocation sizes (bronze_abi.h)
constexpr size_t PLAIN_OBJECT_BYTES   = 56; // BRONZE_ABI_PLAIN_OBJECT_BYTES
constexpr size_t ARRAY_HEADER_BYTES   = BRONZE_ABI_ARRAY_HEADER_BYTES;
constexpr size_t ARRAY_MIN_CAPACITY   = 4;  // BRONZE_ABI_ARRAY_MIN_CAPACITY
constexpr size_t HDR_BYTES            = 8;  // BRONZE_ABI_HDR_BYTES

// HeapObjectHeader kind flags: bits 16..31 of header word (bronze_abi.h)
constexpr uint64_t OBJ_FLAGS_PLAIN       = 0;  // BRONZE_ABI_OBJ_FLAGS_PLAIN
constexpr uint64_t OBJ_FLAGS_ARRAY       = 1;  // BRONZE_ABI_OBJ_FLAGS_ARRAY
constexpr uint64_t OBJ_FLAGS_ENV          = 12; // BRONZE_ABI_OBJ_FLAGS_ENV
constexpr uint64_t OBJ_FLAGS_VALUE_BLOCK  = 19; // BRONZE_ABI_OBJ_FLAGS_VALUE_BLOCK
constexpr uint64_t OBJ_FLAGS_NUMBER_BLOCK = 20; // BRONZE_ABI_OBJ_FLAGS_NUMBER_BLOCK

// NaN-boxing tags & masks (bronze_abi.h)
constexpr uint32_t VALUE_TAG_SHIFT       = 48; // BRONZE_ABI_VALUE_TAG_SHIFT
constexpr uint64_t VALUE_PAYLOAD_MASK    = 0x0000FFFFFFFFFFFFULL; // BRONZE_ABI_VALUE_PAYLOAD_MASK
constexpr uint64_t TAG_OBJECT            = BRONZE_ABI_TAG_OBJECT;

constexpr uint64_t VALUE_TAG_OBJECT      = TAG_OBJECT << VALUE_TAG_SHIFT;
constexpr uint64_t VALUE_TAG_UNDEFINED   = BRONZE_ABI_UNDEFINED_BITS;
constexpr uint64_t VALUE_TAG_HOLE        = BRONZE_ABI_HOLE_BITS;

// Compile-time static assertions verifying Bronze ABI invariants
static_assert(TLS_ALLOC_LIMIT_OFF == TLS_ALLOC_CURSOR_OFF + 8, "Bronze TLS alloc window is {cursor, limit}");
static_assert(PLAIN_OBJECT_BYTES == 56, "Bronze plain object size must be 56 bytes");
static_assert(ARRAY_HEADER_BYTES == 48, "Bronze array header size must be 48 bytes");
static_assert(BRONZE_ABI_OBJ_SHAPE_OFFSET == 8 && BRONZE_ABI_OBJ_OVERFLOW_OFFSET == 16 &&
                  BRONZE_ABI_ARRAY_LENGTH_OFFSET == 24 && BRONZE_ABI_ARRAY_CAPACITY_OFFSET == 28 &&
                  BRONZE_ABI_ARRAY_HEAD_OFFSET == 32 && BRONZE_ABI_ARRAY_BITS_OFFSET == 36 &&
                  BRONZE_ABI_ARRAY_ELEMS_OFFSET == 40,
              "the inline array allocation writes the header word by word");
static_assert(ARRAY_MIN_CAPACITY == 4, "Bronze array min capacity must be 4");
static_assert(HDR_BYTES == 8, "Bronze header bytes must be 8");
static_assert(OBJ_FLAGS_PLAIN == 0, "Bronze HeapKind::Plain must be 0");
static_assert(OBJ_FLAGS_ARRAY == 1, "Bronze HeapKind::Array must be 1");
static_assert(OBJ_FLAGS_ENV == 12, "Bronze HeapKind::Env must be 12");
static_assert(OBJ_FLAGS_VALUE_BLOCK == 19, "Bronze HeapKind::ValueBlock must be 19");
static_assert(OBJ_FLAGS_NUMBER_BLOCK == 20, "Bronze HeapKind::NumberBlock must be 20");
static_assert(VALUE_TAG_OBJECT == (uint64_t{BRONZE_ABI_TAG_OBJECT} << 48), "Bronze Object tag bits mismatch");
static_assert(VALUE_TAG_UNDEFINED == BRONZE_ABI_UNDEFINED_BITS, "Bronze Undefined tag bits mismatch");
static_assert(VALUE_TAG_HOLE == BRONZE_ABI_HOLE_BITS, "Bronze Hole tag bits mismatch");
static_assert(VALUE_PAYLOAD_MASK == 0x0000FFFFFFFFFFFFULL, "Bronze payload mask mismatch");

// Helper to construct Bronze HeapObjectHeader word:
// size (bits 32..63) | flags (bits 16..31) | tag (bits 0..15)
constexpr uint64_t make_header_word(size_t size_bytes, uint64_t flags, uint64_t tag = TAG_OBJECT) {
    return (static_cast<uint64_t>(size_bytes) << 32) | ((flags & 0xFFFFULL) << 16) | (tag & 0xFFFFULL);
}

// A plain object's full header word for `inline_slots` slots (shape.h
// `Shape::bareHeaderFor`).
constexpr uint64_t bareHeaderFor(uint32_t inline_slots) {
    return make_header_word(PLAIN_OBJECT_BYTES + 8u * (inline_slots - BRONZE_ABI_OBJ_INLINE_SLOTS), OBJ_FLAGS_PLAIN,
                            TAG_OBJECT);
}

} // namespace bronze_heap_abi

// Stores the collector's header for a bronze object of `bronze_bytes` (its
// header included) at `at`: the thread's cell-layout header word with the
// size ORed in. The bronze object follows at `at + 8`.
static void store_gc_header(Builder& b, Value* tls_addr, Value* at, size_t bronze_bytes) {
    using namespace bronze_heap_abi;
    Value* cell = b.build_load(Type::i64(), tls_addr, TLS_GC_CELL_HEADER_OFF);
    Value* word = b.build_or(cell, b.build_iconst_i64(static_cast<int64_t>(bronze_bytes)));
    b.build_store(Type::i64(), at, 0, word);
}

Value* AllocLoweringHelper::bump_plain_object(Builder& b, Value* shape, Value* precondition,
                                              BasicBlock* miss, BasicBlock* bb_fast, uint32_t inline_slots,
                                              Value* pretenure_site, Value* memento) {
    using namespace bronze_heap_abi;
    if (pretenure_site) {
        BasicBlock* bb_cur = b.current_block();
        Function* fn = bb_cur->parent();
        BasicBlock* bb_old = b.append_block("old_plain_" + std::to_string(fn->next_block_id()));
        b.position_at_end(bb_cur);
        if (precondition) b.build_br_if(precondition, bb_old, miss);
        else b.build_br(bb_old);
        b.position_at_end(bb_old);
        Value* obj = b.build_call("bronze_alloc_pretenured", Type::i64(), {shape, pretenure_site});
        b.build_br_if(b.build_ne(obj, b.build_iconst_i64(0)), bb_fast, miss);
        b.position_at_end(bb_fast);
        return obj;
    }
    Value* tls_addr = bronze_tls_addr(b);
    // The object's bronze bytes: a constant for a known capacity, else its
    // shape's bare header (shape.h `bare_header`) read once the precondition
    // has said the shape is there to read.
    Value* header_word = nullptr;
    Value* bytes = nullptr;
    if (inline_slots != 0) {
        const uint64_t word = static_cast<uint64_t>(bareHeaderFor(inline_slots));
        header_word = b.build_iconst_i64(static_cast<int64_t>(word));
        bytes = b.build_iconst_i64(static_cast<int64_t>(word >> 32));
    } else {
        BasicBlock* bb_cur = b.current_block();
        Function* fn = bb_cur->parent();
        BasicBlock* bb_sized = b.append_block("tlab_plain_sized_" + std::to_string(fn->next_block_id()));
        b.position_at_end(bb_cur);
        b.build_br_if(precondition, bb_sized, miss);
        b.position_at_end(bb_sized);
        precondition = nullptr;
        header_word = b.build_load(Type::i64(), shape, BRONZE_ABI_SHAPE_BARE_HEADER_OFFSET);
        bytes = b.build_lshr(header_word, b.build_iconst_i64(32));
    }
    Value* cur_cursor = b.build_load(Type::i64(), tls_addr, TLS_ALLOC_CURSOR_OFF);
    Value* cur_limit = b.build_load(Type::i64(), tls_addr, TLS_ALLOC_LIMIT_OFF);
    const size_t extra = memento ? 2 * GC_HDR_BYTES + 8 : GC_HDR_BYTES;
    Value* new_cursor = b.build_add(b.build_add(cur_cursor, bytes), b.build_iconst_i64(static_cast<int64_t>(extra)));
    Value* can_fit = b.build_ule(new_cursor, cur_limit);
    b.build_br_if(precondition ? b.build_and(can_fit, precondition) : can_fit, bb_fast, miss);

    // Fast path: bump pointer and initialize plain object
    b.position_at_end(bb_fast);
    b.build_store(Type::i64(), tls_addr, TLS_ALLOC_CURSOR_OFF, new_cursor);
    if (memento) {
        // The memento: its brass header (its one word's size included), then
        // the counter's address, the last two words of the bump.
        b.build_store(Type::i64(), new_cursor, -16,
                      b.build_load(Type::i64(), tls_addr, BRONZE_TLS_GC_MEMENTO_HEADER_OFF));
        b.build_store(memento->type(), new_cursor, -8, memento);
    }
    Value* cell = b.build_load(Type::i64(), tls_addr, TLS_GC_CELL_HEADER_OFF);
    b.build_store(Type::i64(), cur_cursor, 0, b.build_or(cell, bytes));
    Value* obj_ptr = b.build_add(cur_cursor, b.build_iconst_i64(static_cast<int64_t>(GC_HDR_BYTES)));

    // HeapObjectHeader at obj_ptr (offset 0): Tag::Object, HeapKind::Plain
    // and the size, which is the shape's bare header word.
    b.build_store(Type::i64(), obj_ptr, 0, header_word);

    // ObjectHeader: the shape at 8, the overflow word at 16, and the inline
    // slots from 24, every Value undefined (ObjectHeader::create).
    b.build_store(Type::i64(), obj_ptr, 8, shape);
    Value* undef_val = b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_UNDEFINED));
    b.build_store(Type::i64(), obj_ptr, 16, undef_val);
    constexpr uint32_t kMinSlots = BRONZE_ABI_OBJ_INLINE_SLOTS;
    const uint32_t unrolled = inline_slots != 0 ? inline_slots : kMinSlots;
    for (uint32_t i = 0; i < unrolled; ++i) {
        b.build_store(Type::i64(), obj_ptr, static_cast<int32_t>(24 + i * 8), undef_val);
    }
    if (inline_slots == 0) {
        // The slots past the fourth, when the shape has them: two a step, the
        // next from the front and the next from the object's end (of an odd
        // count the middle one twice). Never a loop: a back edge is polled
        // (brass/mir/interrupt_poll.hpp), the poll's handler may collect, and
        // nothing but `obj_ptr`, a bare address, knows of the object yet.
        constexpr uint32_t kMostPast = BRONZE_ABI_OBJ_OVERFLOW_SLOT - kMinSlots;
        BasicBlock* bb_cur = b.current_block();
        Function* fn = bb_cur->parent();
        const std::string prefix = "tlab_plain_fill_" + std::to_string(fn->next_block_id());
        BasicBlock* bb_done = b.append_block(prefix + "_done");
        b.position_at_end(bb_cur);
        Value* end = b.build_add(obj_ptr, bytes);
        for (uint32_t i = 0; 2 * i < kMostPast; ++i) {
            const size_t filled = PLAIN_OBJECT_BYTES + size_t{16} * i;
            BasicBlock* bb_here = b.current_block();
            BasicBlock* bb_step = b.append_block(prefix + "_" + std::to_string(i));
            b.position_at_end(bb_here);
            b.build_br_if(b.build_ult(b.build_iconst_i64(static_cast<int64_t>(filled)), bytes), bb_step, bb_done);
            b.position_at_end(bb_step);
            b.build_store(Type::i64(), obj_ptr, static_cast<int32_t>(PLAIN_OBJECT_BYTES + 8 * i), undef_val);
            b.build_store(Type::i64(), end, -static_cast<int32_t>(8 * (i + 1)), undef_val);
        }
        b.build_br(bb_done);
        b.position_at_end(bb_done);
    }

    // NaN-box Tag::Object (0xFFF1ULL << 48)
    Value* ptr_mask = b.build_iconst_i64(static_cast<int64_t>(VALUE_PAYLOAD_MASK));
    Value* masked_ptr = b.build_and(obj_ptr, ptr_mask);
    return b.build_or(masked_ptr, b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_OBJECT)));
}

Value* AllocLoweringHelper::lower_create_object_bronze(Builder& b, uint32_t inline_slots) {
    using namespace bronze_heap_abi;
    BasicBlock* bb_current = b.current_block();
    Function* fn = bb_current->parent();
    uint32_t bid = fn->next_block_id();
    std::string prefix = "tlab_obj_bronze_" + std::to_string(bid);

    BasicBlock* bb_fast = b.append_block(prefix + "_fast");
    BasicBlock* bb_fallback = b.append_block(prefix + "_fallback");
    BasicBlock* bb_merge = b.append_block(prefix + "_merge");
    Value* merge_val = b.add_block_param(bb_merge, Type::i64());

    b.position_at_end(bb_current);
    // The sized roots sit in the TLS block's `plain_shapes`, zero until the
    // runtime has made the one asked for (bronze_create_object_sized).
    const int32_t shape_off = inline_slots == 0
                                  ? TLS_PLAIN_SHAPE_OFF
                                  : static_cast<int32_t>(BRONZE_TLS_PLAIN_SHAPES_OFF + 8 * inline_slots);
    Value* plain_shape = b.build_load(Type::i64(), bronze_tls_addr(b), shape_off);
    Value* has_shape = b.build_ne(plain_shape, b.build_iconst_i64(0));
    Value* obj_val = bump_plain_object(b, plain_shape, has_shape, bb_fallback, bb_fast,
                                       inline_slots == 0 ? BRONZE_ABI_OBJ_INLINE_SLOTS : inline_slots);
    b.build_br(bb_merge, {obj_val});

    // Fallback path
    b.position_at_end(bb_fallback);
    Value* fallback_val = create_object_call(b, inline_slots);
    b.build_br(bb_merge, {fallback_val});

    // Merge block
    b.position_at_end(bb_merge);
    return merge_val;
}

Value* AllocLoweringHelper::lower_create_array_bronze(Builder& b, Value* size_val, uint32_t param_count) {
    using namespace bronze_heap_abi;
    BasicBlock* bb_current = b.current_block();
    Function* fn = bb_current->parent();
    uint32_t bid = fn->next_block_id();
    std::string prefix = "tlab_arr_bronze_" + std::to_string(bid);

    BasicBlock* bb_fast = b.append_block(prefix + "_fast");
    BasicBlock* bb_fallback = b.append_block(prefix + "_fallback");
    BasicBlock* bb_merge = b.append_block(prefix + "_merge");
    Value* merge_val = b.add_block_param(bb_merge, Type::i64());

    b.position_at_end(bb_current);

    uint32_t cap = (param_count < ARRAY_MIN_CAPACITY) ? static_cast<uint32_t>(ARRAY_MIN_CAPACITY) : param_count;
    size_t elem_block_bytes = HDR_BYTES + static_cast<size_t>(cap) * 8;
    // Two collector objects: the array header and its elements block, each
    // behind its own collector header.
    size_t total_needed = GC_HDR_BYTES + ARRAY_HEADER_BYTES + GC_HDR_BYTES + elem_block_bytes;

    Value* tls_addr = bronze_tls_addr(b);
    // The thread's bare array shape, zero until the runtime has made it
    // (rtArrayShape publishes it): the fallback builds it.
    Value* array_shape = b.build_load(Type::i64(), tls_addr, BRONZE_TLS_ARRAY_SHAPE_OFF);
    Value* has_shape = b.build_ne(array_shape, b.build_iconst_i64(0));
    Value* cur_cursor = b.build_load(Type::i64(), tls_addr, TLS_ALLOC_CURSOR_OFF);
    Value* cur_limit = b.build_load(Type::i64(), tls_addr, TLS_ALLOC_LIMIT_OFF);

    Value* new_cursor = b.build_add(cur_cursor, b.build_iconst_i64(static_cast<int64_t>(total_needed)));
    Value* can_alloc = b.build_ule(new_cursor, cur_limit);
    b.build_br_if(b.build_and(can_alloc, has_shape), bb_fast, bb_fallback);

    // Fast path
    b.position_at_end(bb_fast);
    b.build_store(Type::i64(), tls_addr, TLS_ALLOC_CURSOR_OFF, new_cursor);

    store_gc_header(b, tls_addr, cur_cursor, ARRAY_HEADER_BYTES);
    Value* arr_ptr = b.build_add(cur_cursor, b.build_iconst_i64(static_cast<int64_t>(GC_HDR_BYTES)));
    Value* elem_gc_hdr =
        b.build_add(cur_cursor, b.build_iconst_i64(static_cast<int64_t>(GC_HDR_BYTES + ARRAY_HEADER_BYTES)));
    store_gc_header(b, tls_addr, elem_gc_hdr, elem_block_bytes);
    Value* elem_ptr = b.build_add(
        cur_cursor, b.build_iconst_i64(static_cast<int64_t>(GC_HDR_BYTES + ARRAY_HEADER_BYTES + GC_HDR_BYTES)));

    // 1. ArrayHeader (at arr_ptr):
    // Word 0 (offset 0): size=48, flags=HeapKind::Array (1), tag=Tag::Object (0xFFF1)
    constexpr uint64_t ARR_W0 = make_header_word(ARRAY_HEADER_BYTES, OBJ_FLAGS_ARRAY, TAG_OBJECT);
    b.build_store(Type::i64(), arr_ptr, 0, b.build_iconst_i64(static_cast<int64_t>(ARR_W0)));

    // Word 1 (offset 8): the bare array shape; word 2 (offset 16): the
    // overflow block, undefined (ArrayHeader::create).
    b.build_store(Type::i64(), arr_ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET, array_shape);
    Value* undef_val = b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_UNDEFINED));
    b.build_store(Type::i64(), arr_ptr, BRONZE_ABI_OBJ_OVERFLOW_OFFSET, undef_val);

    // Word 3 (offset 24): length (lower 32) = param_count, capacity (upper 32) = cap
    uint64_t arr_w3 = static_cast<uint64_t>(param_count) | (static_cast<uint64_t>(cap) << 32);
    b.build_store(Type::i64(), arr_ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET,
                  b.build_iconst_i64(static_cast<int64_t>(arr_w3)));

    // Word 4 (offset 32): head_offset=0, reserved: NUMBERS for an empty
    // array (no element below its length is anything but a Number), else 0.
    const uint64_t arr_w4 = param_count == 0 ? uint64_t{BRONZE_ABI_ARRAY_BIT_NUMBERS} << 32 : 0;
    b.build_store(Type::i64(), arr_ptr, BRONZE_ABI_ARRAY_HEAD_OFFSET,
                  b.build_iconst_i64(static_cast<int64_t>(arr_w4)));

    // Word 5 (offset 40): elements = Tag::Object boxed elem_ptr
    Value* ptr_mask = b.build_iconst_i64(static_cast<int64_t>(VALUE_PAYLOAD_MASK));
    Value* masked_elem_ptr = b.build_and(elem_ptr, ptr_mask);
    Value* elem_val = b.build_or(masked_elem_ptr, b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_OBJECT)));
    b.build_store(Type::i64(), arr_ptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET, elem_val);

    // 2. Elements Block (at elem_ptr):
    // Word 0 (offset 0): size=elem_block_bytes, flags=NumberBlock (empty) or ValueBlock, tag=Tag::Object (0xFFF1)
    uint64_t elem_w0 = make_header_word(elem_block_bytes,
                                        param_count == 0 ? OBJ_FLAGS_NUMBER_BLOCK : OBJ_FLAGS_VALUE_BLOCK, TAG_OBJECT);
    b.build_store(Type::i64(), elem_ptr, 0, b.build_iconst_i64(static_cast<int64_t>(elem_w0)));

    // Offsets 8..8+cap*8: slots initialized to Value::fromHole() (0xFFF7000000000000ULL)
    Value* hole_val = b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_HOLE));
    for (uint32_t i = 0; i < cap; ++i) {
        b.build_store(Type::i64(), elem_ptr, static_cast<int32_t>(8 + i * 8), hole_val);
    }

    // Tagged array Value
    Value* masked_arr_ptr = b.build_and(arr_ptr, ptr_mask);
    Value* res_val = b.build_or(masked_arr_ptr, b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_OBJECT)));
    b.build_br(bb_merge, {res_val});

    // Fallback path
    b.position_at_end(bb_fallback);
    Value* fallback_val = b.build_call("bronze_create_array", Type::i64(), {size_val});
    if (param_count == 0) {
        // The same object the fast path makes: born NUMBERS with NumberBlock.
        Value* p = b.build_and(fallback_val, b.build_iconst_i64(static_cast<int64_t>(VALUE_PAYLOAD_MASK)));
        Value* bits = b.build_load(Type::i32(), p, BRONZE_ABI_ARRAY_BITS_OFFSET);
        b.build_store(Type::i32(), p, BRONZE_ABI_ARRAY_BITS_OFFSET,
                      b.build_or(bits, b.build_iconst_i32(BRONZE_ABI_ARRAY_BIT_NUMBERS)));
        Value* elems = b.build_and(b.build_load(Type::i64(), p, BRONZE_ABI_ARRAY_ELEMS_OFFSET),
                                   b.build_iconst_i64(static_cast<int64_t>(VALUE_PAYLOAD_MASK)));
        constexpr int32_t kNumBlockLow =
            static_cast<int32_t>((uint32_t{OBJ_FLAGS_NUMBER_BLOCK} << 16) | uint32_t{TAG_OBJECT});
        b.build_store(Type::i32(), elems, 0, b.build_iconst_i32(kNumBlockLow));
    }
    b.build_br(bb_merge, {fallback_val});

    // Merge block
    b.position_at_end(bb_merge);
    return merge_val;
}

Value* AllocLoweringHelper::lower_env_create_bronze(Builder& b, Value* parent_val, Value* size_val, uint32_t param_count) {
    using namespace bronze_heap_abi;
    BasicBlock* bb_current = b.current_block();
    Function* fn = bb_current->parent();
    uint32_t bid = fn->next_block_id();
    std::string prefix = "tlab_env_bronze_" + std::to_string(bid);

    BasicBlock* bb_fast = b.append_block(prefix + "_fast");
    BasicBlock* bb_fallback = b.append_block(prefix + "_fallback");
    BasicBlock* bb_merge = b.append_block(prefix + "_merge");
    Value* merge_val = b.add_block_param(bb_merge, Type::i64());

    b.position_at_end(bb_current);

    size_t total_size = 16 + static_cast<size_t>(param_count) * 8;

    Value* tls_addr = bronze_tls_addr(b);
    Value* cur_cursor = b.build_load(Type::i64(), tls_addr, TLS_ALLOC_CURSOR_OFF);
    Value* cur_limit = b.build_load(Type::i64(), tls_addr, TLS_ALLOC_LIMIT_OFF);

    Value* new_cursor =
        b.build_add(cur_cursor, b.build_iconst_i64(static_cast<int64_t>(GC_HDR_BYTES + total_size)));
    Value* can_alloc = b.build_ule(new_cursor, cur_limit);
    b.build_br_if(can_alloc, bb_fast, bb_fallback);

    // Fast path
    b.position_at_end(bb_fast);
    b.build_store(Type::i64(), tls_addr, TLS_ALLOC_CURSOR_OFF, new_cursor);
    store_gc_header(b, tls_addr, cur_cursor, total_size);

    Value* env_ptr = b.build_add(cur_cursor, b.build_iconst_i64(static_cast<int64_t>(GC_HDR_BYTES)));

    // Word 0 (offset 0): size=total_size, flags=HeapKind::Env (12), tag=Tag::Object (0xFFF1)
    uint64_t w0 = make_header_word(total_size, OBJ_FLAGS_ENV, TAG_OBJECT);
    b.build_store(Type::i64(), env_ptr, 0, b.build_iconst_i64(static_cast<int64_t>(w0)));

    // Word 1 (offset 8): parent = parent_val
    b.build_store(Type::i64(), env_ptr, 8, parent_val);

    // Slots (offsets 16, 24, ...): Value::fromUndefined() (0xFFF6000000000000ULL)
    Value* undef_val = b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_UNDEFINED));
    for (uint32_t i = 0; i < param_count; ++i) {
        b.build_store(Type::i64(), env_ptr, static_cast<int32_t>(16 + i * 8), undef_val);
    }

    // Tagged env Value
    Value* ptr_mask = b.build_iconst_i64(static_cast<int64_t>(VALUE_PAYLOAD_MASK));
    Value* masked_env_ptr = b.build_and(env_ptr, ptr_mask);
    Value* res_val = b.build_or(masked_env_ptr, b.build_iconst_i64(static_cast<int64_t>(VALUE_TAG_OBJECT)));
    b.build_br(bb_merge, {res_val});

    // Fallback path
    b.position_at_end(bb_fallback);
    Value* fallback_val = b.build_call("bronze_env_create", Type::i64(), {parent_val, size_val});
    b.build_br(bb_merge, {fallback_val});

    // Merge block
    b.position_at_end(bb_merge);
    return merge_val;
}

} // namespace il2mir
