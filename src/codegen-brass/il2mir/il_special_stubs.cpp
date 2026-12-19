// Specialized site stubs (il_prop_stubs.h): `instanceof` site cells and
// bare NUMBERS array `.length = n` truncation behind way-0 property writes.

#include "il_prop_stubs.h"

#include "il_abi.h"
#include "il_property.h"

#include <brass/mir/block.hpp>
#include <brass/mir/function.hpp>
#include <brass/mir/module.hpp>

#include <string>

namespace il2mir {

namespace {

constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr int64_t kPayloadLimit = int64_t{1} << 48;
constexpr int32_t kPlainHeaderLow = (BRONZE_ABI_OBJ_FLAGS_PLAIN << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr int32_t kTypeOfUndefinedIdx = 0;
constexpr int32_t kTypeOfObjectIdx = 1;
constexpr int32_t kTypeOfBooleanIdx = 2;
constexpr int32_t kTypeOfNumberIdx = 3;
constexpr int32_t kTypeOfStringIdx = 4;
constexpr int32_t kTypeOfFunctionIdx = 5;
constexpr int32_t kTypeOfSymbolIdx = 6;
constexpr int32_t kTypeOfBigIntIdx = 7;

Value* imm(Builder& b, int64_t v) { return b.build_iconst_i64(v); }

Value* tls(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    return (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                               : b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

}  // namespace

// An `instanceof` site's fast stub (BRONZE_ABI_INSTANCEOF_CELL_*): checks
// published GC-rooted ctor identity, primitive tag, cell memo, and TLS
// mega_instanceof, delegating the 8-link prototype walk and cache fill to walk_sym.
void build_instanceof_stub(Function* fn, const std::string& walk_sym) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* obj = b.add_block_param(entry, Type::i64());
    Value* ctor = b.add_block_param(entry, Type::i64());
    Value* cell = b.add_block_param(entry, Type::i64());
    BasicBlock* certified = b.append_block("io_certified");
    BasicBlock* object = b.append_block("io_object");
    BasicBlock* primitive = b.append_block("io_primitive");
    BasicBlock* memo_hit = b.append_block("io_memo_hit");
    BasicBlock* mega_check = b.append_block("io_mega_chk");
    BasicBlock* mega_probe = b.append_block("io_mega");
    BasicBlock* mega_t = b.append_block("io_mega_t");
    BasicBlock* mega_hit = b.append_block("io_mega_hit");
    BasicBlock* walk_bb = b.append_block("io_walk_call");
    walk_bb->set_cold();
    BasicBlock* helper = b.append_block("io_helper");
    helper->set_cold();
    auto word_at = [&](int32_t w) { return b.build_load(Type::i64(), cell, w * 8); };

    b.position_at_end(entry);
    b.build_br_if(b.build_eq(ctor, word_at(BRONZE_ABI_INSTANCEOF_CELL_CTOR)), certified, helper);

    // Every object value carries its Shape* at BRONZE_ABI_OBJ_SHAPE_OFFSET, and
    // the cell / mega_instanceof table only ever record Plain, TypedArray, or
    // bare-Array shapes, so shape0 matching is sufficient without a kind load.
    b.position_at_end(certified);
    Value* ptr = b.build_xor(obj, imm(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(ptr, imm(b, kPayloadLimit)), object, primitive);
    b.position_at_end(object);
    Value* shape0 = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    b.build_br_if(b.build_eq(shape0, word_at(BRONZE_ABI_INSTANCEOF_CELL_SHAPE)), memo_hit, mega_check);
    b.position_at_end(memo_hit);
    b.build_ret(b.build_trunc_i32(word_at(BRONZE_ABI_INSTANCEOF_CELL_ANSWER)));

    b.position_at_end(mega_check);
    Value* inst_shape = word_at(BRONZE_ABI_INSTANCEOF_CELL_INSTANCE);
    b.build_br_if(b.build_ne(inst_shape, imm(b, 0)), mega_probe, helper);

    b.position_at_end(mega_probe);
    Value* h32 = b.build_trunc_i32(b.build_lshr(b.build_xor(shape0, inst_shape), imm(b, 4)));
    Value* h_raw = b.build_mul(h32, b.build_iconst_i32(static_cast<int32_t>(0x9e3779b1u)));
    Value* mega_idx =
        b.build_zext_i64(b.build_lshr(h_raw, b.build_iconst_i32(32 - BRONZE_ABI_MEGA_INSTANCEOF_BITS)));
    Value* tls_base1 = tls(b);
    Value* mega_at = b.build_add(
        tls_base1, b.build_add(b.build_shl(mega_idx, imm(b, 4)), imm(b, BRONZE_TLS_MEGA_INSTANCEOF_OFF)));
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), mega_at, 0), shape0), mega_t, walk_bb);
    b.position_at_end(mega_t);
    Value* w1 = b.build_load(Type::i64(), mega_at, 8);
    Value* diff = b.build_xor(w1, inst_shape);
    b.build_br_if(b.build_ule(diff, imm(b, 1)), mega_hit, walk_bb);
    b.position_at_end(mega_hit);
    b.build_ret(b.build_trunc_i32(diff));

    b.position_at_end(walk_bb);
    b.build_ret(b.build_call(walk_sym, Type::i32(), {obj, ctor, cell}));

    b.position_at_end(primitive);
    b.build_ret(b.build_iconst_i32(0));
    b.position_at_end(helper);
    b.build_ret(
        b.build_and(b.build_call("bronze_instanceof_cell", Type::i32(), {obj, ctor, cell}), b.build_iconst_i32(1)));
    fn->rebuild_cfg_predecessors();
}

void build_instanceof_walk_stub(Function* fn) {
    constexpr int kMaxInstanceofWalk = 8;
    constexpr int32_t kTypedArrayHeaderLow = (BRONZE_ABI_OBJ_FLAGS_TYPED_ARRAY << 16) | BRONZE_ABI_TAG_OBJECT;
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* obj = b.add_block_param(entry, Type::i64());
    Value* ctor = b.add_block_param(entry, Type::i64());
    Value* cell = b.add_block_param(entry, Type::i64());
    BasicBlock* yes = b.append_block("iow_yes");
    BasicBlock* no = b.append_block("iow_no");
    BasicBlock* helper = b.append_block("iow_helper");
    auto plain_at = [&](Value* p) {
        return b.build_eq(b.build_load(Type::i32(), p, 0), b.build_iconst_i32(kPlainHeaderLow));
    };
    auto ta_at = [&](Value* p) {
        return b.build_eq(b.build_load(Type::i32(), p, 0), b.build_iconst_i32(kTypedArrayHeaderLow));
    };

    b.position_at_end(entry);
    Value* ptr = b.build_xor(obj, imm(b, static_cast<int64_t>(kObjectTagBits)));
    Value* shape0 = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    Value* cptr = b.build_xor(ctor, imm(b, static_cast<int64_t>(kObjectTagBits)));
    Value* target = b.build_load(Type::i64(), cptr, BRONZE_ABI_FN_PROTOTYPE_OFFSET);
    Value* inst_shape = b.build_load(Type::i64(), cptr, BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET);
    Value* tls_base = tls(b);
    Value* h32 = b.build_trunc_i32(b.build_lshr(b.build_xor(shape0, inst_shape), imm(b, 4)));
    Value* h_raw = b.build_mul(h32, b.build_iconst_i32(static_cast<int32_t>(0x9e3779b1u)));
    Value* mega_idx =
        b.build_zext_i64(b.build_lshr(h_raw, b.build_iconst_i32(32 - BRONZE_ABI_MEGA_INSTANCEOF_BITS)));
    Value* mega_at = b.build_add(
        tls_base, b.build_add(b.build_shl(mega_idx, imm(b, 4)), imm(b, BRONZE_TLS_MEGA_INSTANCEOF_OFF)));
    Value* cur = ptr;
    for (int link = 1; link <= kMaxInstanceofWalk; ++link) {
        const bool last = link == kMaxInstanceofWalk;
        const std::string at = "iow_link" + std::to_string(link);
        BasicBlock* here = b.current_block();
        BasicBlock* plain = b.append_block(at + "_plain");
        BasicBlock* rooted = b.append_block(at + "_root");
        BasicBlock* other = b.append_block(at + "_other");
        BasicBlock* not_obj = last ? nullptr : b.append_block(at + "_notobj");
        BasicBlock* is_obj = last ? nullptr : b.append_block(at + "_obj");
        b.position_at_end(here);
        Value* ok_link = (link == 1) ? b.build_or(plain_at(cur), ta_at(cur)) : plain_at(cur);
        b.build_br_if(ok_link, plain, helper);
        b.position_at_end(plain);
        Value* root = b.build_load(Type::i64(), b.build_load(Type::i64(), cur, BRONZE_ABI_OBJ_SHAPE_OFFSET),
                                   BRONZE_ABI_SHAPE_ROOT_OFFSET);
        b.build_br_if(b.build_ne(root, imm(b, 0)), rooted, helper);
        b.position_at_end(rooted);
        Value* proto = b.build_load(Type::i64(), root, BRONZE_ABI_SHAPE_PROTO_OFFSET);
        b.build_br_if(b.build_eq(proto, target), yes, other);
        b.position_at_end(other);
        Value* is_null = b.build_eq(proto, imm(b, static_cast<int64_t>(kNullTag)));
        if (last) {
            b.build_br_if(is_null, no, helper);
            break;
        }
        Value* pptr = b.build_xor(proto, imm(b, static_cast<int64_t>(kObjectTagBits)));
        b.build_br_if(b.build_ult(pptr, imm(b, kPayloadLimit)), is_obj, not_obj);
        b.position_at_end(not_obj);
        b.build_br_if(is_null, no, helper);
        b.position_at_end(is_obj);
        cur = pptr;
    }

    // Cache non-dictionary and immortal (sealed/frozen) dictionary shapes in
    // both the site cell and TLS mega_instanceof table.
    auto remember = [&](BasicBlock* from_bb, int64_t answer, const char* tag) {
        BasicBlock* bb_store_mega = b.append_block(std::string("iow_store_mega_") + tag);
        BasicBlock* bb_done = b.append_block(std::string("iow_done_") + tag);
        b.position_at_end(from_bb);
        Value* dict_ptr = b.build_load(Type::i64(), shape0, BRONZE_ABI_SHAPE_DICT_OFFSET);
        Value* immortal = b.build_zext_i64(b.build_load(Type::i8(), shape0, BRONZE_ABI_SHAPE_IMMORTAL_DICT_OFFSET));
        Value* cacheable = b.build_or(b.build_eq(dict_ptr, imm(b, 0)), b.build_ne(immortal, imm(b, 0)));
        b.build_store(Type::i64(), cell, BRONZE_ABI_INSTANCEOF_CELL_SHAPE * 8,
                      b.build_select(cacheable, shape0, imm(b, 0)));
        b.build_store(Type::i64(), cell, BRONZE_ABI_INSTANCEOF_CELL_ANSWER * 8, imm(b, answer));
        b.build_br_if(cacheable, bb_store_mega, bb_done);
        b.position_at_end(bb_store_mega);
        b.build_store(Type::i64(), mega_at, 0, shape0);
        b.build_store(Type::i64(), mega_at, 8, b.build_or(inst_shape, imm(b, answer)));
        b.build_br(bb_done);
        b.position_at_end(bb_done);
        b.build_ret(b.build_iconst_i32(static_cast<int32_t>(answer)));
    };
    remember(yes, 1, "yes");
    remember(no, 0, "no");
    b.position_at_end(helper);
    b.build_ret(
        b.build_and(b.build_call("bronze_instanceof_cell", Type::i32(), {obj, ctor, cell}), b.build_iconst_i32(1)));
    fn->rebuild_cfg_predecessors();
}

void build_hole_fill_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* at = b.add_block_param(entry, Type::i64());
    Value* count = b.add_block_param(entry, Type::i64());
    BasicBlock* bb_loop = b.append_block("hf_loop");
    Value* i = b.add_block_param(bb_loop, Type::i64());
    BasicBlock* bb_done = b.append_block("hf_done");

    b.position_at_end(entry);
    Value* hole_bits = imm(b, static_cast<int64_t>(BRONZE_ABI_HOLE_BITS));
    b.build_br(bb_loop, {imm(b, 0)});

    b.position_at_end(bb_loop);
    b.build_store_indexed(Type::i64(), at, i, 8, 0, hole_bits);
    Value* next = b.build_add(i, imm(b, 1));
    b.build_br_if(b.build_ult(next, count), bb_loop, {next}, bb_done, {});

    b.position_at_end(bb_done);
    b.build_ret_void();
    fn->rebuild_cfg_predecessors();
}

// Fast path for `arr.length = n` on bare arrays (shrinking or keeping length
// in [0, min(length, 2^31 - 1)]): updates header length (and resets
// head_offset when zero) with no IC walk and no C++ call. What a NUMBERS array
// had past it stays; any other's elements there are made holes.
void build_prop_set_length_stub(Function* fn, const std::string& prop_set_sym, const std::string& hole_fill_sym) {
    constexpr int32_t kArrayHeaderLow = (BRONZE_ABI_OBJ_FLAGS_ARRAY << 16) | BRONZE_ABI_TAG_OBJECT;
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* obj = b.add_block_param(entry, Type::i64());
    Value* key = b.add_block_param(entry, Type::i32());
    Value* val = b.add_block_param(entry, Type::i64());
    Value* site = b.add_block_param(entry, Type::ptr());
    Value* mode = b.add_block_param(entry, Type::i32());
    BasicBlock* bb_obj = b.append_block("psl_obj");
    BasicBlock* bb_num = b.append_block("psl_num");
    BasicBlock* bb_trunc = b.append_block("psl_trunc");
    BasicBlock* bb_clear_holes = b.append_block("psl_clear_holes");
    BasicBlock* bb_fill = b.append_block("psl_fill");
    BasicBlock* bb_set_len = b.append_block("psl_set_len");
    BasicBlock* bb_zero_head = b.append_block("psl_zero_head");
    BasicBlock* bb_done = b.append_block("psl_done");
    BasicBlock* bb_fallback = b.append_block("psl_fallback");

    b.position_at_end(entry);
    Value* ptr = b.build_xor(obj, imm(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(ptr, imm(b, kPayloadLimit)), bb_obj, bb_fallback);

    b.position_at_end(bb_obj);
    Value* is_arr = b.build_eq(b.build_load(Type::i32(), ptr, 0), b.build_iconst_i32(kArrayHeaderLow));
    Value* is_bare = b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET),
                                b.build_load(Type::i64(), tls(b), BRONZE_TLS_ARRAY_SHAPE_OFF));
    Value* bits = b.build_load(Type::i32(), ptr, BRONZE_ABI_ARRAY_BITS_OFFSET);
    Value* is_nums = b.build_ne(b.build_and(bits, b.build_iconst_i32(BRONZE_ABI_ARRAY_BIT_NUMBERS)),
                                b.build_iconst_i32(0));
    Value* is_num_val = b.build_ule(val, imm(b, static_cast<int64_t>(kBronzeNumberMaxBits)));
    b.build_br_if(b.build_and(b.build_and(is_arr, is_bare), is_num_val), bb_num, bb_fallback);

    b.position_at_end(bb_num);
    Value* f = b.build_bitcast_f64_i64(val);
    Value* u = b.build_fptosi_i32(f);
    Value* len = b.build_load(Type::i32(), ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET);
    Value* nonneg = b.build_sge(u, b.build_iconst_i32(0));
    Value* shrink = b.build_ule(u, len);
    Value* exact = b.build_eq(b.build_sitofp_f64_i32(u), f);
    b.build_br_if(b.build_and(b.build_and(nonneg, shrink), exact), bb_trunc, bb_fallback);

    b.position_at_end(bb_trunc);
    b.build_br_if(b.build_or(is_nums, b.build_eq(u, len)), bb_set_len, bb_clear_holes);

    b.position_at_end(bb_clear_holes);
    Value* elems_word = b.build_load(Type::i64(), ptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
    Value* has_elems = b.build_eq(b.build_lshr(elems_word, imm(b, BRONZE_ABI_VALUE_TAG_SHIFT)),
                                  imm(b, BRONZE_ABI_TAG_OBJECT));
    Value* head = b.build_zext_i64(b.build_load(Type::i32(), ptr, BRONZE_ABI_ARRAY_HEAD_OFFSET));
    Value* cap = b.build_zext_i64(b.build_load(Type::i32(), ptr, BRONZE_ABI_ARRAY_CAPACITY_OFFSET));
    Value* end_idx = b.build_zext_i64(len);
    Value* fits_cap = b.build_ule(b.build_add(head, end_idx), cap);
    Value* block = b.build_and(elems_word, imm(b, 0x0000FFFFFFFFFFFFULL));
    b.build_br_if(b.build_and(has_elems, fits_cap), bb_fill, bb_fallback);

    // (Never by a loop here: its back edge would be polled, the poll's handler
    // may collect, and the array is known here only by its bare address.)
    b.position_at_end(bb_fill);
    Value* from = b.build_zext_i64(u);
    Value* first = b.build_add(b.build_add(block, imm(b, BRONZE_ABI_HDR_BYTES)),
                               b.build_shl(b.build_add(head, from), imm(b, 3)));
    b.build_call(hole_fill_sym, Type::void_type(), {first, b.build_sub(end_idx, from)});
    b.build_br(bb_set_len);

    b.position_at_end(bb_set_len);
    b.build_store(Type::i32(), ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET, u);
    b.build_br_if(b.build_eq(u, b.build_iconst_i32(0)), bb_zero_head, bb_done);

    b.position_at_end(bb_zero_head);
    b.build_store(Type::i32(), ptr, BRONZE_ABI_ARRAY_HEAD_OFFSET, b.build_iconst_i32(0));
    b.build_br(bb_done);

    b.position_at_end(bb_done);
    b.build_ret_void();

    b.position_at_end(bb_fallback);
    b.build_call(prop_set_sym, Type::void_type(), {obj, key, val, site, mode});
    b.build_ret_void();
    fn->rebuild_cfg_predecessors();
}

void emit_tlab_init_overflow_block(Builder& b, Value* ptr, Value* raw_overflow, Value* new_slot,
                                    BasicBlock* ok, BasicBlock* fallback) {
    constexpr int64_t kInitCap = 8;
    constexpr int64_t kBlockBytes = BRONZE_ABI_HDR_BYTES + kInitCap * 8;
    constexpr int64_t kAllocBytes = 8 + kBlockBytes;
    static_assert(kBlockBytes == 72 && kBlockBytes % 8 == 0);
    constexpr uint64_t kBlockHeaderWord =
        (uint64_t{kBlockBytes} << 32) |
        (uint64_t{BRONZE_ABI_OBJ_FLAGS_SLOT_BLOCK} << 16) | uint64_t{BRONZE_ABI_TAG_OBJECT};

    BasicBlock* entry = b.current_block();
    BasicBlock* bb_tlab = b.append_block("ovf_tlab");
    BasicBlock* bb_init = b.append_block("ovf_init");

    b.position_at_end(entry);
    Value* undef = imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS));
    Value* fits_init = b.build_ult(new_slot, imm(b, kBronzeObjOverflowSlot + kInitCap));
    Value* is_undef = b.build_eq(raw_overflow, undef);
    b.build_br_if(b.build_and(fits_init, is_undef), bb_tlab, fallback);

    b.position_at_end(bb_tlab);
    Value* tls_ptr = tls(b);
    Value* gc_hdr = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_GC_CELL_HEADER_OFF);
    Value* cursor = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_ALLOC_CURSOR_OFF);
    Value* limit = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_ALLOC_LIMIT_OFF);
    Value* new_cursor = b.build_add(cursor, imm(b, kAllocBytes));
    Value* can_bump = b.build_and(b.build_ne(gc_hdr, imm(b, 0)), b.build_ule(new_cursor, limit));
    b.build_br_if(can_bump, bb_init, fallback);

    b.position_at_end(bb_init);
    b.build_store(Type::i64(), tls_ptr, BRONZE_TLS_ALLOC_CURSOR_OFF, new_cursor);
    b.build_store(Type::i64(), cursor, 0, b.build_or(gc_hdr, imm(b, kBlockBytes)));
    Value* blk = b.build_add(cursor, imm(b, 8));
    b.build_store(Type::i64(), blk, 0, imm(b, static_cast<int64_t>(kBlockHeaderWord)));
    for (int64_t i = 0; i < kInitCap; ++i) {
        b.build_store(Type::i64(), blk, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES + i * 8), undef);
    }
    Value* tagged_blk = b.build_or(blk, imm(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_store(Type::i64(), ptr, kBronzeObjOverflowOffset, tagged_blk);
    b.build_write_barrier(b.build_add(ptr, imm(b, kBronzeObjOverflowOffset)), tagged_blk);
    b.build_br(ok);
}

void emit_mega_prop_probe(Builder& b, Value* shape, Value* key, BasicBlock* hit, BasicBlock* miss) {
    const auto mul = static_cast<int64_t>(BRONZE_ABI_MEGA_PROP_HASH_MUL);
    Value* hash = b.build_zext_i64(b.build_load(Type::i32(), shape, BRONZE_ABI_SHAPE_MEGA_HASH_OFFSET));
    Value* h = b.build_mul(b.build_xor(hash, b.build_mul(key, imm(b, mul))), imm(b, mul));
    Value* index = b.build_lshr(h, imm(b, 64 - BRONZE_ABI_MEGA_PROP_BITS));
    static_assert(BRONZE_ABI_MEGA_PROP_ENTRY_WORDS * 8 == 32, "an entry is 32 bytes");
    Value* at = b.build_add(tls(b), b.build_add(b.build_shl(index, imm(b, 5)), imm(b, BRONZE_TLS_MEGA_PROP_OFF)));
    BasicBlock* cur = b.current_block();
    BasicBlock* mega_key = b.append_block(std::string(cur->name()) + "_mkey");
    BasicBlock* mega_hit = b.append_block(std::string(cur->name()) + "_mhit");
    b.position_at_end(cur);
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), at, BRONZE_ABI_IC_SHAPE_OFFSET), shape), mega_key, miss);
    b.position_at_end(mega_key);
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), at, BRONZE_ABI_MEGA_PROP_KEY_WORD * 8), key), mega_hit, miss);
    b.position_at_end(mega_hit);
    b.build_br(hit, {b.build_load(Type::i64(), at, BRONZE_ABI_IC_SLOT_OFFSET),
                     b.build_load(Type::i64(), at, BRONZE_ABI_IC_EPOCH_OFFSET)});
}

void emit_walk_to_holder(Builder& b, Value* shape, Value* links, BasicBlock* found) {
    constexpr int64_t kMaxWalk = 8;
    const std::string p = std::string(b.current_block()->name()) + "_walk";
    Value* cur_shape = shape;
    for (int64_t link = 1; link <= kMaxWalk; ++link) {
        const std::string at = p + std::to_string(link);
        BasicBlock* cur = b.current_block();
        Value* root = b.build_load(Type::i64(), cur_shape, BRONZE_ABI_SHAPE_ROOT_OFFSET);
        Value* proto = b.build_load(Type::i64(), root, BRONZE_ABI_SHAPE_PROTO_OFFSET);
        Value* pptr = b.build_xor(proto, imm(b, static_cast<int64_t>(kObjectTagBits)));
        if (link == kMaxWalk) {
            b.build_br(found, {pptr});
            return;
        }
        BasicBlock* deeper = b.append_block(at + "_deeper");
        b.position_at_end(cur);
        b.build_br_if(b.build_eq(links, imm(b, link)), found, {pptr}, deeper, {});
        b.position_at_end(deeper);
        cur_shape = b.build_load(Type::i64(), pptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    }
}

void build_super_get_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* proto = b.add_block_param(entry, Type::i64());
    Value* key = b.add_block_param(entry, Type::i32());
    Value* this_val = b.add_block_param(entry, Type::i64());
    Value* cell = b.add_block_param(entry, Type::i64());
    BasicBlock* object = b.append_block("sg_object");
    BasicBlock* shape_chk = b.append_block("sg_shape");
    BasicBlock* cell_chk = b.append_block("sg_cell");
    BasicBlock* probe = b.append_block("sg_probe");
    BasicBlock* mega_hit = b.append_block("sg_mega_hit");
    Value* mega_word = b.add_block_param(mega_hit, Type::i64());
    Value* mega_epoch = b.add_block_param(mega_hit, Type::i64());
    BasicBlock* cell_latch = b.append_block("sg_latch");
    BasicBlock* hit = b.append_block("sg_hit");
    Value* word = b.add_block_param(hit, Type::i64());
    Value* epoch = b.add_block_param(hit, Type::i64());
    BasicBlock* own = b.append_block("sg_own");
    BasicBlock* chain = b.append_block("sg_chain");
    BasicBlock* walkable = b.append_block("sg_walk");
    BasicBlock* holder_bb = b.append_block("sg_holder");
    Value* holder = b.add_block_param(holder_bb, Type::i64());
    BasicBlock* stale = b.append_block("sg_stale");
    stale->set_cold();
    BasicBlock* stale_clear = b.append_block("sg_stale_clear");
    stale_clear->set_cold();
    BasicBlock* helper = b.append_block("sg_helper");
    helper->set_cold();

    b.position_at_end(entry);
    Value* ptr = b.build_xor(proto, imm(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(ptr, imm(b, kPayloadLimit)), object, helper);
    b.position_at_end(object);
    b.build_br_if(b.build_eq(b.build_load(Type::i32(), ptr, 0), b.build_iconst_i32(kPlainHeaderLow)), shape_chk, helper);

    b.position_at_end(shape_chk);
    Value* shape = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    b.build_br_if(b.build_ne(cell, imm(b, 0)), cell_chk, probe);

    b.position_at_end(cell_chk);
    Value* cell_hit = b.build_eq(b.build_load(Type::i64(), cell, 0), shape);
    b.build_br_if(cell_hit, hit,
                  {b.build_load(Type::i64(), cell, 8), b.build_load(Type::i64(), cell, 16)}, probe, {});

    b.position_at_end(probe);
    emit_mega_prop_probe(b, shape, b.build_zext_i64(key), mega_hit, helper);

    b.position_at_end(mega_hit);
    b.build_br_if(b.build_ne(cell, imm(b, 0)), cell_latch, {}, hit, {mega_word, mega_epoch});

    b.position_at_end(cell_latch);
    b.build_store(Type::i64(), cell, 0, shape);
    b.build_store(Type::i64(), cell, 8, mega_word);
    b.build_store(Type::i64(), cell, 16, mega_epoch);
    b.build_br(hit, {mega_word, mega_epoch});

    b.position_at_end(hit);
    Value* depth = b.build_lshr(word, imm(b, 32));
    Value* slot = b.build_and(word, imm(b, 0xFFFFFFFFLL));
    Value* own_data = b.build_or(b.build_eq(depth, imm(b, 0)),
                                 b.build_or(b.build_eq(depth, imm(b, BRONZE_ABI_IC_DEPTH_DOUBLE_FLAG)),
                                            b.build_eq(depth, imm(b, BRONZE_ABI_IC_DEPTH_OBJECT_FLAG))));
    b.build_br_if(own_data, own, chain);

    b.position_at_end(own);
    b.build_ret(PropertyLoweringHelper::load_slot_at(b, ptr, slot));

    b.position_at_end(chain);
    // Non-accessor chain entries have depth in 1..8 and hold while proto epoch matches.
    Value* depth_ok = b.build_ult(b.build_sub(depth, imm(b, 1)), imm(b, 8));
    Value* epoch_ok = b.build_eq(epoch, b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
    b.build_br_if(b.build_and(depth_ok, epoch_ok), walkable, stale);

    b.position_at_end(stale);
    b.build_br_if(b.build_ne(cell, imm(b, 0)), stale_clear, helper);

    b.position_at_end(stale_clear);
    b.build_store(Type::i64(), cell, 0, imm(b, 0));
    b.build_br(helper);

    b.position_at_end(walkable);
    emit_walk_to_holder(b, shape, depth, holder_bb);
    b.position_at_end(holder_bb);
    b.build_ret(PropertyLoweringHelper::load_slot_at(b, holder, slot));

    b.position_at_end(helper);
    b.build_ret(b.build_call("bronze_super_get", Type::i64(), {proto, key, this_val}));
    fn->rebuild_cfg_predecessors();
}

void build_typeof_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* val = b.add_block_param(entry, Type::i64());
    BasicBlock* bb_tagged = b.append_block("to_tagged");
    BasicBlock* bb_obj = b.append_block("to_obj");
    BasicBlock* bb_not_fn = b.append_block("to_not_fn");
    BasicBlock* bb_kind = b.append_block("to_kind");
    Value* kind_idx = b.add_block_param(bb_kind, Type::i32());
    BasicBlock* bb_helper = b.append_block("to_helper");
    bb_helper->set_cold();

    BasicBlock* bb_check_num = b.append_block("to_check_num");
    b.position_at_end(entry);
    Value* tbl = b.build_load(Type::i64(), tls(b), BRONZE_TLS_TYPEOF_STRINGS_OFF);
    b.build_br_if(b.build_ne(tbl, imm(b, 0)), bb_check_num, bb_helper);

    b.position_at_end(bb_check_num);
    b.build_br_if(b.build_ule(val, imm(b, static_cast<int64_t>(kBronzeNumberMaxBits))), bb_kind,
                  {b.build_iconst_i32(kTypeOfNumberIdx)}, bb_tagged, {});

    b.position_at_end(bb_tagged);
    Value* tag32 = b.build_trunc_i32(b.build_lshr(val, imm(b, BRONZE_ABI_VALUE_TAG_SHIFT)));
    BasicBlock* bb_str = b.append_block("to_str");
    BasicBlock* bb_imm = b.append_block("to_imm");
    BasicBlock* bb_imm_nonbool = b.append_block("to_imm_nonbool");
    BasicBlock* bb_bool = b.append_block("to_bool");
    BasicBlock* bb_null = b.append_block("to_null");
    BasicBlock* bb_undef = b.append_block("to_undef");
    BasicBlock* bb_sym = b.append_block("to_sym");
    BasicBlock* bb_big = b.append_block("to_big");
    b.position_at_end(bb_tagged);
    b.build_switch(tag32, bb_helper,
                   {SwitchCase(BRONZE_ABI_TAG_OBJECT, bb_obj),
                    SwitchCase(BRONZE_ABI_TAG_STRING, bb_str),
                    SwitchCase(BRONZE_ABI_TAG_IMMEDIATE, bb_imm),
                    SwitchCase(BRONZE_ABI_TAG_SYMBOL, bb_sym),
                    SwitchCase(BRONZE_ABI_TAG_BIGINT, bb_big)});

    b.position_at_end(bb_imm);
    b.build_br_if(b.build_ule(val, imm(b, static_cast<int64_t>(BRONZE_ABI_TRUE_BITS))), bb_bool, bb_imm_nonbool);

    b.position_at_end(bb_imm_nonbool);
    b.build_br_if(b.build_eq(val, imm(b, static_cast<int64_t>(kNullTag))), bb_null, bb_undef);

    b.position_at_end(bb_obj);
    Value* ptr = b.build_xor(val, imm(b, static_cast<int64_t>(kObjectTagBits)));
    Value* flags16 = b.build_lshr(b.build_load(Type::i32(), ptr, 0), b.build_iconst_i32(16));
    b.build_br_if(b.build_eq(flags16, b.build_iconst_i32(BRONZE_ABI_OBJ_FLAGS_FUNCTION)), bb_kind,
                  {b.build_iconst_i32(kTypeOfFunctionIdx)}, bb_not_fn, {});

    b.position_at_end(bb_not_fn);
    b.build_br_if(b.build_eq(flags16, b.build_iconst_i32(BRONZE_ABI_OBJ_FLAGS_PROXY)), bb_helper, {}, bb_kind,
                  {b.build_iconst_i32(kTypeOfObjectIdx)});

    b.position_at_end(bb_str);
    b.build_br(bb_kind, {b.build_iconst_i32(kTypeOfStringIdx)});
    b.position_at_end(bb_bool);
    b.build_br(bb_kind, {b.build_iconst_i32(kTypeOfBooleanIdx)});
    b.position_at_end(bb_null);
    b.build_br(bb_kind, {b.build_iconst_i32(kTypeOfObjectIdx)});
    b.position_at_end(bb_undef);
    b.build_br(bb_kind, {b.build_iconst_i32(kTypeOfUndefinedIdx)});
    b.position_at_end(bb_sym);
    b.build_br(bb_kind, {b.build_iconst_i32(kTypeOfSymbolIdx)});
    b.position_at_end(bb_big);
    b.build_br(bb_kind, {b.build_iconst_i32(kTypeOfBigIntIdx)});

    b.position_at_end(bb_kind);
    b.build_ret(b.build_load_indexed(Type::i64(), tbl, b.build_zext_i64(kind_idx), 8, 0));

    b.position_at_end(bb_helper);
    b.build_ret(b.build_call("bronze_typeof", Type::i64(), {val}));
    fn->rebuild_cfg_predecessors();
}

void build_create_function_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* code = b.add_block_param(entry, Type::ptr());
    Value* arity = b.add_block_param(entry, Type::i32());
    Value* length = b.add_block_param(entry, Type::i32());
    Value* name_key = b.add_block_param(entry, Type::i32());
    Value* fn_flags = b.add_block_param(entry, Type::i32());
    Value* env_bits = b.add_block_param(entry, Type::i64());

    BasicBlock* bb_name_lookup = b.append_block("cfn_name");
    BasicBlock* bb_alloc = b.append_block("cfn_alloc");
    Value* name_ptr_param = b.add_block_param(bb_alloc, Type::i64());
    Value* len_param = b.add_block_param(bb_alloc, Type::i32());
    BasicBlock* bb_init = b.append_block("cfn_init");
    BasicBlock* bb_helper = b.append_block("cfn_helper");
    bb_helper->set_cold();

    b.position_at_end(entry);
    // Exclude native/class constructors and inline-slot predictions cleanly.
    constexpr uint32_t kFastRefuseMask =
        0xFFFFFF00u | BRONZE_ABI_FN_FLAG_NATIVE | BRONZE_ABI_FN_FLAG_CLASS_CTOR;
    Value* flags_ok = b.build_eq(b.build_and(fn_flags, b.build_iconst_i32(static_cast<int32_t>(kFastRefuseMask))),
                                 b.build_iconst_i32(0));
    Value* tls_ptr = tls(b);
    Value* fshape = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_FUNCTION_SHAPE_OFF);
    Value* gc_hdr = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_GC_CELL_HEADER_OFF);
    Value* pre_ok = b.build_and(flags_ok, b.build_and(b.build_ne(fshape, imm(b, 0)), b.build_ne(gc_hdr, imm(b, 0))));
    b.build_br_if(pre_ok, bb_name_lookup, bb_helper);

    b.position_at_end(bb_name_lookup);
    BasicBlock* bb_has_name = b.append_block("cfn_has_name");
    BasicBlock* bb_key_in_tbl = b.append_block("cfn_key_tbl");
    b.position_at_end(bb_name_lookup);
    b.build_br_if(b.build_eq(name_key, b.build_iconst_i32(static_cast<int32_t>(BRONZE_ABI_FN_NAME_NONE))), bb_alloc,
                  {imm(b, 0), b.build_iconst_i32(0)}, bb_has_name, {});

    b.position_at_end(bb_has_name);
    Value* key_u64 = b.build_zext_i64(name_key);
    Value* key_count = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_KEY_HEADER_COUNT_OFF);
    b.build_br_if(b.build_ult(key_u64, key_count), bb_key_in_tbl, bb_helper);

    b.position_at_end(bb_key_in_tbl);
    Value* key_tbl = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_KEY_HEADER_TBL_OFF);
    Value* name_hdr = b.build_load_indexed(Type::i64(), key_tbl, key_u64, 8, 0);
    b.build_br_if(b.build_ne(name_hdr, imm(b, 0)), bb_alloc, {name_hdr, length}, bb_helper, {});

    b.position_at_end(bb_alloc);
    Value* cursor = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_ALLOC_CURSOR_OFF);
    Value* limit = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_ALLOC_LIMIT_OFF);
    Value* new_cursor = b.build_add(cursor, imm(b, 8 + BRONZE_ABI_FN_HEADER_BYTES));
    b.build_br_if(b.build_ule(new_cursor, limit), bb_init, bb_helper);

    b.position_at_end(bb_init);
    b.build_store(Type::i64(), tls_ptr, BRONZE_TLS_ALLOC_CURSOR_OFF, new_cursor);
    b.build_store(Type::i64(), cursor, 0, b.build_or(gc_hdr, imm(b, BRONZE_ABI_FN_HEADER_BYTES)));
    Value* fn_ptr = b.build_add(cursor, imm(b, 8));
    Value* tagged_fn = b.build_or(fn_ptr, imm(b, static_cast<int64_t>(kObjectTagBits)));
    constexpr uint64_t kFnHeaderWord =
        (uint64_t{BRONZE_ABI_FN_HEADER_BYTES} << 32) |
        (uint64_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << 16) | uint64_t{BRONZE_ABI_TAG_OBJECT};
    b.build_store(Type::i64(), fn_ptr, 0, imm(b, static_cast<int64_t>(kFnHeaderWord)));
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET, fshape);
    Value* undef = imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS));
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_OBJ_OVERFLOW_OFFSET, undef);
    b.build_store(Type::ptr(), fn_ptr, BRONZE_ABI_FN_CODE_OFFSET, code);
    Value* env_val = b.build_select(b.build_eq(env_bits, undef), tagged_fn, env_bits);
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_FN_ENV_OFFSET, env_val);
    Value* realm = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_REALM_SLOT_OFF);
    Value* flags_word =
        b.build_or(b.build_zext_i64(fn_flags), b.build_shl(realm, imm(b, BRONZE_ABI_FN_REALM_SHIFT)));
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_FN_FLAGS_WORD_OFFSET, flags_word);
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_FN_PROTOTYPE_OFFSET, undef);
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET, imm(b, 0));
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_FN_NAME_OFFSET, name_ptr_param);
    b.build_store(Type::i32(), fn_ptr, BRONZE_ABI_FN_ARITY_OFFSET, arity);
    b.build_store(Type::i32(), fn_ptr, BRONZE_ABI_FN_LENGTH_OFFSET, len_param);
    b.build_store(Type::i64(), fn_ptr, BRONZE_ABI_FN_PARENT_OFFSET, undef);
    b.build_ret(tagged_fn);

    b.position_at_end(bb_helper);
    b.build_ret(
        b.build_call("bronze_create_function", Type::i64(), {code, arity, length, name_key, fn_flags, env_bits}));
    fn->rebuild_cfg_predecessors();
}

void build_bigint_cmp_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* a = b.add_block_param(entry, Type::i64());
    Value* bp = b.add_block_param(entry, Type::i64());
    BasicBlock* bb_sign = b.append_block("bc_sign");
    BasicBlock* bb_len = b.append_block("bc_len");
    BasicBlock* bb_loop = b.append_block("bc_loop");
    Value* idx = b.add_block_param(bb_loop, Type::i64());
    BasicBlock* bb_step = b.append_block("bc_step");
    BasicBlock* bb_limbs_diff = b.append_block("bc_limbs_diff");
    BasicBlock* bb_apply_sign = b.append_block("bc_apply_sign");
    Value* mag_order = b.add_block_param(bb_apply_sign, Type::i32());
    BasicBlock* bb_ret0 = b.append_block("bc_ret0");

    b.position_at_end(entry);
    b.build_br_if(b.build_eq(a, bp), bb_ret0, bb_sign);

    b.position_at_end(bb_ret0);
    b.build_ret(b.build_iconst_i32(0));

    b.position_at_end(bb_sign);
    Value* aneg = b.build_load(Type::i32(), a, BRONZE_ABI_BIGINT_NEGATIVE_OFFSET);
    Value* bneg = b.build_load(Type::i32(), bp, BRONZE_ABI_BIGINT_NEGATIVE_OFFSET);
    BasicBlock* bb_diff_sign = b.append_block("bc_diff_sign");
    b.position_at_end(bb_sign);
    b.build_br_if(b.build_eq(aneg, bneg), bb_len, bb_diff_sign);

    b.position_at_end(bb_diff_sign);
    b.build_ret(b.build_select(b.build_ne(aneg, b.build_iconst_i32(0)), b.build_iconst_i32(-1),
                               b.build_iconst_i32(1)));

    b.position_at_end(bb_len);
    Value* na = b.build_load(Type::i32(), a, BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
    Value* nb = b.build_load(Type::i32(), bp, BRONZE_ABI_BIGINT_LIMB_COUNT_OFFSET);
    BasicBlock* bb_len_diff = b.append_block("bc_len_diff");
    b.position_at_end(bb_len);
    b.build_br_if(b.build_eq(na, nb), bb_loop, {b.build_zext_i64(na)}, bb_len_diff, {});

    b.position_at_end(bb_len_diff);
    Value* len_cmp = b.build_select(b.build_ult(na, nb), b.build_iconst_i32(-1), b.build_iconst_i32(1));
    b.build_br(bb_apply_sign, {len_cmp});

    b.position_at_end(bb_loop);
    b.build_br_if(b.build_eq(idx, imm(b, 0)), bb_ret0, {}, bb_step, {});

    b.position_at_end(bb_step);
    Value* next_idx = b.build_sub(idx, imm(b, 1));
    Value* al = b.build_load_indexed(Type::i64(), a, next_idx, 8, BRONZE_ABI_BIGINT_LIMBS_OFFSET);
    Value* bl = b.build_load_indexed(Type::i64(), bp, next_idx, 8, BRONZE_ABI_BIGINT_LIMBS_OFFSET);
    b.build_br_if(b.build_eq(al, bl), bb_loop, {next_idx}, bb_limbs_diff, {});

    b.position_at_end(bb_limbs_diff);
    Value* limb_cmp = b.build_select(b.build_ult(al, bl), b.build_iconst_i32(-1), b.build_iconst_i32(1));
    b.build_br(bb_apply_sign, {limb_cmp});

    b.position_at_end(bb_apply_sign);
    Value* signed_res = b.build_select(b.build_ne(aneg, b.build_iconst_i32(0)),
                                       b.build_sub(b.build_iconst_i32(0), mag_order), mag_order);
    b.build_ret(signed_res);
    fn->rebuild_cfg_predecessors();
}

}  // namespace il2mir
