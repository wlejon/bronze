// Fast module stubs for Function.prototype.apply and Op::CollectionOp
// (il_prop_stubs.h): avoid C++ runtime entry and Rooted<Value> guards on the
// hot monomorphic/monobranded paths, falling back to bronze_function_apply and
// bronze_collection_op for exotic receivers, complex arg arrays, or cold
// lookup states.

#include "il_prop_stubs.h"

#include "il_abi.h"
#include "il_call_entry.h"

#include <brass/mir/block.hpp>
#include <brass/mir/function.hpp>
#include <brass/mir/module.hpp>

#include <string>

namespace il2mir {

namespace {

constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr uint64_t kStringTagBits = uint64_t{BRONZE_ABI_TAG_STRING} << 48;
constexpr uint64_t kBigIntTagBits = uint64_t{BRONZE_ABI_TAG_BIGINT} << 48;
constexpr int64_t kPayloadLimit = int64_t{1} << 48;
constexpr int32_t kPlainHeaderLow = (BRONZE_ABI_OBJ_FLAGS_PLAIN << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr int32_t kArrayHeaderLow = (BRONZE_ABI_OBJ_FLAGS_ARRAY << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr uint64_t kStableIndexBits = 0xC000000000000000ULL;
constexpr int64_t kCollectionSlotsBytes = 56;
constexpr int32_t kMapHeaderBytes = BRONZE_ABI_PLAIN_OBJECT_BYTES + static_cast<int32_t>(kCollectionSlotsBytes);
constexpr int32_t kMaxApplyArgs = 4;
constexpr int32_t kMaxCollectionProbeSteps = 16;

Value* imm64(Builder& b, int64_t v) { return b.build_iconst_i64(v); }
Value* imm32(Builder& b, int32_t v) { return b.build_iconst_i32(v); }

Value* read_tls(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    return (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                               : b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

// Identical mix64 finalizer to runtime/map_probe.h so open-addressed bucket
// indices match MapHeader::rehash / setFast / probeEntry bit-for-bit.
Value* build_mix64(Builder& b, Value* x) {
    x = b.build_xor(x, b.build_lshr(x, imm64(b, 30)));
    x = b.build_mul(x, imm64(b, static_cast<int64_t>(0xBF58476D1CE4E5B9ULL)));
    x = b.build_xor(x, b.build_lshr(x, imm64(b, 27)));
    x = b.build_mul(x, imm64(b, static_cast<int64_t>(0x94D049BB133111EBULL)));
    x = b.build_xor(x, b.build_lshr(x, imm64(b, 31)));
    return x;
}

}  // namespace

void build_fn_apply_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);

    BasicBlock* entry = b.append_block("entry");
    Value* recv = b.add_block_param(entry, Type::i64());
    Value* this_arg = b.add_block_param(entry, Type::i64());
    Value* arg_arr = b.add_block_param(entry, Type::i64());

    BasicBlock* bb_not_obj = b.append_block("ap_not_obj");
    bb_not_obj->set_cold();
    BasicBlock* bb_zero = b.append_block("ap_zero");
    BasicBlock* bb_arr_hdr = b.append_block("ap_arr_hdr");
    BasicBlock* bb_arr_len = b.append_block("ap_arr_len");
    BasicBlock* bb_arr_elems = b.append_block("ap_arr_elems");
    BasicBlock* bb_arr_cap = b.append_block("ap_arr_cap");
    BasicBlock* bb_call = b.append_block("ap_call");
    BasicBlock* bb_copy2 = b.append_block("ap_copy2");
    Value* h1_in = b.add_block_param(bb_copy2, Type::i32());
    BasicBlock* bb_copy3 = b.append_block("ap_copy3");
    Value* h2_in = b.add_block_param(bb_copy3, Type::i32());
    BasicBlock* bb_copy4 = b.append_block("ap_copy4");
    Value* h3_in = b.add_block_param(bb_copy4, Type::i32());
    BasicBlock* bb_hole_chk = b.append_block("ap_hole_chk");
    Value* any_hole = b.add_block_param(bb_hole_chk, Type::i32());
    BasicBlock* bb_dispatch = b.append_block("ap_dispatch");
    BasicBlock* bb_slow = b.append_block("ap_slow");
    bb_slow->set_cold();

    b.position_at_end(entry);
    // Keep stack_argv at function entry (zeroed by prologue for GC safety).
    Value* stack_argv = b.build_alloca_tagged(kMaxApplyArgs);
    Value* aptr = b.build_xor(arg_arr, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(aptr, imm64(b, kPayloadLimit)), bb_arr_hdr, bb_not_obj);

    b.position_at_end(bb_not_obj);
    Value* is_undef = b.build_eq(arg_arr, imm64(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)));
    Value* is_null = b.build_eq(arg_arr, imm64(b, static_cast<int64_t>(BRONZE_ABI_NULL_BITS)));
    b.build_br_if(b.build_or(is_undef, is_null), bb_zero, bb_slow);

    b.position_at_end(bb_zero);
    Value* fn0 = direct_callee(b, recv, imm32(b, 0), bb_slow);
    b.build_ret(call_function_code(b, fn0, this_arg, imm32(b, 0), stack_argv));

    b.position_at_end(bb_arr_hdr);
    Value* hdr_ok = b.build_eq(b.build_load(Type::i32(), aptr, 0), imm32(b, kArrayHeaderLow));
    Value* tls_base = read_tls(b);
    Value* arr_shape = b.build_load(Type::i64(), tls_base, BRONZE_TLS_ARRAY_SHAPE_OFF);
    Value* shape_ok = b.build_and(b.build_ne(arr_shape, imm64(b, 0)),
                                  b.build_eq(b.build_load(Type::i64(), aptr, BRONZE_ABI_OBJ_SHAPE_OFFSET), arr_shape));
    b.build_br_if(b.build_and(hdr_ok, shape_ok), bb_arr_len, bb_slow);

    b.position_at_end(bb_arr_len);
    Value* len = b.build_load(Type::i32(), aptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET);
    b.build_br_if(b.build_eq(len, imm32(b, 0)), bb_zero, bb_arr_elems);

    b.position_at_end(bb_arr_elems);
    Value* elems_word = b.build_load(Type::i64(), aptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
    Value* elems_ptr = b.build_xor(elems_word, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* elems_ok =
        b.build_and(b.build_ule(len, imm32(b, kMaxApplyArgs)), b.build_ult(elems_ptr, imm64(b, kPayloadLimit)));
    b.build_br_if(elems_ok, bb_arr_cap, bb_slow);

    b.position_at_end(bb_arr_cap);
    Value* head = b.build_load(Type::i32(), aptr, BRONZE_ABI_ARRAY_HEAD_OFFSET);
    Value* cap = b.build_load(Type::i32(), aptr, BRONZE_ABI_ARRAY_CAPACITY_OFFSET);
    Value* cap_ok = b.build_and(b.build_ule(head, cap), b.build_ule(len, b.build_sub(cap, head)));
    b.build_br_if(cap_ok, bb_call, bb_slow);

    b.position_at_end(bb_call);
    Value* fn_ptr = direct_callee(b, recv, len, bb_slow);
    Value* base = b.build_add(elems_ptr, b.build_shl(b.build_zext_i64(head), imm64(b, 3)));
    Value* hole_bits = imm64(b, static_cast<int64_t>(BRONZE_ABI_HOLE_BITS));
    Value* e0 = b.build_load(Type::i64(), base, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_store(Type::i64(), stack_argv, 0, e0);
    Value* h0 = b.build_eq(e0, hole_bits);
    b.build_br_if(b.build_eq(len, imm32(b, 1)), bb_hole_chk, {h0}, bb_copy2, {h0});

    b.position_at_end(bb_copy2);
    Value* e1 = b.build_load(Type::i64(), base, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES) + 8);
    b.build_store(Type::i64(), stack_argv, 8, e1);
    Value* h1 = b.build_or(h1_in, b.build_eq(e1, hole_bits));
    b.build_br_if(b.build_eq(len, imm32(b, 2)), bb_hole_chk, {h1}, bb_copy3, {h1});

    b.position_at_end(bb_copy3);
    Value* e2 = b.build_load(Type::i64(), base, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES) + 16);
    b.build_store(Type::i64(), stack_argv, 16, e2);
    Value* h2 = b.build_or(h2_in, b.build_eq(e2, hole_bits));
    b.build_br_if(b.build_eq(len, imm32(b, 3)), bb_hole_chk, {h2}, bb_copy4, {h2});

    b.position_at_end(bb_copy4);
    Value* e3 = b.build_load(Type::i64(), base, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES) + 24);
    b.build_store(Type::i64(), stack_argv, 24, e3);
    Value* h3 = b.build_or(h3_in, b.build_eq(e3, hole_bits));
    b.build_br(bb_hole_chk, {h3});

    b.position_at_end(bb_hole_chk);
    b.build_br_if(any_hole, bb_slow, {}, bb_dispatch, {});

    b.position_at_end(bb_dispatch);
    b.build_ret(call_function_code(b, fn_ptr, this_arg, len, stack_argv));

    b.position_at_end(bb_slow);
    b.build_ret(b.build_call("bronze_function_apply", Type::i64(), {recv, this_arg, arg_arr}));
    fn->rebuild_cfg_predecessors();
}

void build_collection_op_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);

    BasicBlock* entry = b.append_block("entry");
    Value* recv = b.add_block_param(entry, Type::i64());
    Value* key = b.add_block_param(entry, Type::i64());
    Value* op = b.add_block_param(entry, Type::i32());

    BasicBlock* bb_obj = b.append_block("co_obj");
    BasicBlock* bb_brand = b.append_block("co_brand");
    BasicBlock* bb_weak = b.append_block("co_weak");
    BasicBlock* bb_strong = b.append_block("co_strong");
    BasicBlock* bb_idx = b.append_block("co_idx");
    BasicBlock* bb_epoch_chk = b.append_block("co_epoch");
    BasicBlock* bb_anchor = b.append_block("co_anchor");
    BasicBlock* bb_hash = b.append_block("co_hash");
    BasicBlock* bb_hash_weak = b.append_block("co_hash_weak");
    BasicBlock* bb_hash_strong = b.append_block("co_hash_strong");
    BasicBlock* bb_hash_num = b.append_block("co_hash_num");
    BasicBlock* bb_hash_num_ok = b.append_block("co_hash_num_ok");
    BasicBlock* bb_not_num = b.append_block("co_not_num");
    BasicBlock* bb_hash_str = b.append_block("co_hash_str");
    BasicBlock* bb_probe_init = b.append_block("co_probe_init");
    Value* key_hash = b.add_block_param(bb_probe_init, Type::i64());
    Value* is_str = b.add_block_param(bb_probe_init, Type::i32());
    Value* key_interned = b.add_block_param(bb_probe_init, Type::i32());
    Value* probe_key = b.add_block_param(bb_probe_init, Type::i64());
    BasicBlock* bb_probe = b.append_block("co_probe");
    Value* b_idx = b.add_block_param(bb_probe, Type::i32());
    Value* step = b.add_block_param(bb_probe, Type::i32());
    BasicBlock* bb_bucket = b.append_block("co_bucket");
    BasicBlock* bb_cmp = b.append_block("co_cmp");
    Value* slot_p1 = b.add_block_param(bb_cmp, Type::i32());
    BasicBlock* bb_miss = b.append_block("co_miss");
    BasicBlock* bb_hit = b.append_block("co_hit");
    Value* hit_slot = b.add_block_param(bb_hit, Type::i64());
    BasicBlock* bb_not_eq = b.append_block("co_noteq");
    Value* cmp_key = b.add_block_param(bb_not_eq, Type::i64());
    BasicBlock* bb_str_ne = b.append_block("co_strne");
    BasicBlock* bb_str_k = b.append_block("co_strk");
    BasicBlock* bb_next = b.append_block("co_next");
    BasicBlock* bb_slow = b.append_block("co_slow");
    bb_slow->set_cold();

    b.position_at_end(entry);
    Value* ptr = b.build_xor(recv, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* in_range =
        b.build_and(b.build_ule(op, imm32(b, BRONZE_ABI_COLLECTION_WEAK_HAS)),
                    b.build_ult(ptr, imm64(b, kPayloadLimit)));
    b.build_br_if(in_range, bb_obj, bb_slow);

    b.position_at_end(bb_obj);
    Value* hdr_ok = b.build_eq(b.build_load(Type::i32(), ptr, 0), imm32(b, kPlainHeaderLow));
    Value* sz_ok = b.build_eq(b.build_load(Type::i32(), ptr, BRONZE_ABI_HDR_SIZE_OFFSET), imm32(b, kMapHeaderBytes));
    b.build_br_if(b.build_and(hdr_ok, sz_ok), bb_brand, bb_slow);

    b.position_at_end(bb_brand);
    Value* tls_base = read_tls(b);
    Value* brand = b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_BRAND_OFFSET);
    Value* is_weak = b.build_uge(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET));
    b.build_br_if(is_weak, bb_weak, bb_strong);

    b.position_at_end(bb_strong);
    Value* strong_cls = b.build_select(b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_SET_HAS)),
                                       imm64(b, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_SET),
                                       imm64(b, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_MAP));
    Value* expected_strong = b.build_load(Type::i64(), b.build_add(tls_base, strong_cls), 0);
    Value* strong_ok = b.build_and(b.build_ne(brand, imm64(b, 0)), b.build_eq(brand, expected_strong));
    b.build_br_if(strong_ok, bb_idx, bb_slow);

    b.position_at_end(bb_weak);
    Value* key_obj = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kObjectTagBits))),
                                 imm64(b, kPayloadLimit));
    Value* wm_brand =
        b.build_load(Type::i64(), tls_base, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_WEAKMAP);
    Value* ws_brand =
        b.build_load(Type::i64(), tls_base, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_WEAKSET);
    Value* wm_ok = b.build_eq(brand, wm_brand);
    Value* weak_brand_ok = b.build_select(
        b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET)), wm_ok, b.build_or(wm_ok, b.build_eq(brand, ws_brand)));
    Value* weak_ok = b.build_and(b.build_ne(brand, imm64(b, 0)), b.build_and(key_obj, weak_brand_ok));
    b.build_br_if(weak_ok, bb_idx, bb_slow);

    b.position_at_end(bb_idx);
    Value* idx_ptr = b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_INDEX_OFFSET),
                                 imm64(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(idx_ptr, imm64(b, kPayloadLimit)), bb_epoch_chk, bb_slow);

    b.position_at_end(bb_epoch_chk);
    Value* idx_epoch = b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_INDEX_EPOCH_OFFSET);
    Value* stable = b.build_eq(idx_epoch, imm64(b, static_cast<int64_t>(kStableIndexBits)));
    BasicBlock* bb_reloc = b.append_block("co_reloc");
    b.position_at_end(bb_epoch_chk);
    b.build_br_if(stable, bb_anchor, bb_reloc);

    b.position_at_end(bb_reloc);
    Value* ep_ptr = b.build_load(Type::i64(), tls_base, BRONZE_TLS_RELOCATION_EPOCH_PTR_OFF);
    BasicBlock* bb_reloc_cmp = b.append_block("co_reloc_cmp");
    b.position_at_end(bb_reloc);
    b.build_br_if(b.build_ne(ep_ptr, imm64(b, 0)), bb_reloc_cmp, bb_slow);
    b.position_at_end(bb_reloc_cmp);
    Value* cur_epoch_bits = b.build_bitcast_i64_f64(b.build_sitofp_f64_i64(b.build_load(Type::i64(), ep_ptr, 0)));
    Value* epoch_eq = b.build_eq(idx_epoch, cur_epoch_bits);
    b.build_br_if(epoch_eq, bb_anchor, bb_slow);

    b.position_at_end(bb_anchor);
    Value* idx_anchor = b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_INDEX_ANCHOR_OFFSET);
    Value* anchor_ok = b.build_eq(idx_anchor, b.build_bitcast_i64_f64(b.build_sitofp_f64_i64(ptr)));
    Value* idx_bytes = b.build_sub(b.build_load(Type::i32(), idx_ptr, BRONZE_ABI_HDR_SIZE_OFFSET),
                                   imm32(b, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES)));
    Value* bucket_count = b.build_lshr(idx_bytes, imm32(b, 2));
    b.build_br_if(b.build_and(anchor_ok, b.build_ne(bucket_count, imm32(b, 0))), bb_hash, bb_slow);

    b.position_at_end(bb_hash);
    b.build_br_if(is_weak, bb_hash_weak, bb_hash_strong);

    b.position_at_end(bb_hash_weak);
    b.build_br(bb_probe_init, {build_mix64(b, key), imm32(b, 0), imm32(b, 0), key});

    b.position_at_end(bb_hash_strong);
    Value* is_num = b.build_ule(key, imm64(b, static_cast<int64_t>(BRONZE_ABI_NUMBER_MAX_BITS)));
    b.build_br_if(is_num, bb_hash_num, bb_not_num);

    b.position_at_end(bb_hash_num);
    Value* is_nan = b.build_ugt(b.build_shl(key, imm64(b, 1)), imm64(b, static_cast<int64_t>(0xFFE0000000000000ULL)));
    b.build_br_if(is_nan, bb_slow, bb_hash_num_ok);

    b.position_at_end(bb_hash_num_ok);
    Value* norm_key =
        b.build_select(b.build_eq(key, imm64(b, static_cast<int64_t>(0x8000000000000000ULL))), imm64(b, 0), key);
    b.build_br(bb_probe_init, {build_mix64(b, norm_key), imm32(b, 0), imm32(b, 0), norm_key});

    b.position_at_end(bb_not_num);
    Value* is_big = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kBigIntTagBits))),
                                imm64(b, kPayloadLimit));
    BasicBlock* bb_not_num_big = b.append_block("co_nnb");
    b.position_at_end(bb_not_num);
    b.build_br_if(is_big, bb_slow, bb_not_num_big);

    b.position_at_end(bb_not_num_big);
    Value* sptr = b.build_xor(key, imm64(b, static_cast<int64_t>(kStringTagBits)));
    BasicBlock* bb_hash_ident = b.append_block("co_hash_id");
    b.position_at_end(bb_not_num_big);
    b.build_br_if(b.build_ult(sptr, imm64(b, kPayloadLimit)), bb_hash_str, bb_hash_ident);

    b.position_at_end(bb_hash_ident);
    b.build_br(bb_probe_init, {build_mix64(b, key), imm32(b, 0), imm32(b, 0), key});

    b.position_at_end(bb_hash_str);
    Value* sflags = b.build_load(Type::i32(), sptr, BRONZE_ABI_STRING_FLAGS_OFFSET);
    Value* has_hash = b.build_ne(b.build_and(sflags, imm32(b, BRONZE_ABI_STRING_HASHED_BIT)), imm32(b, 0));
    BasicBlock* bb_str_hashed = b.append_block("co_str_hashed");
    b.position_at_end(bb_hash_str);
    b.build_br_if(has_hash, bb_str_hashed, bb_slow);

    b.position_at_end(bb_str_hashed);
    Value* shash =
        build_mix64(b, b.build_zext_i64(b.build_and(sflags, imm32(b, static_cast<int32_t>(BRONZE_ABI_STRING_HASH_MASK)))));
    Value* skind = b.build_load(Type::i32(), sptr, 0);
    Value* key_is_interned =
        b.build_ne(b.build_and(skind, imm32(b, BRONZE_ABI_STRING_INTERNED_BIT << 16)), imm32(b, 0));
    b.build_br(bb_probe_init, {shash, imm32(b, 1), key_is_interned, key});

    b.position_at_end(bb_probe_init);
    Value* entries_ptr = b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_ENTRIES_OFFSET),
                                     imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* mask = b.build_sub(bucket_count, imm32(b, 1));
    Value* start_b = b.build_and(b.build_trunc_i32(key_hash), mask);
    b.build_br(bb_probe, {start_b, imm32(b, 0)});

    b.position_at_end(bb_probe);
    b.build_br_if(b.build_ult(step, imm32(b, kMaxCollectionProbeSteps)), bb_bucket, bb_slow);

    b.position_at_end(bb_bucket);
    Value* sp1 = b.build_load_indexed(Type::i32(), idx_ptr, b.build_zext_i64(b_idx), 4,
                                      static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_br_if(b.build_eq(sp1, imm32(b, 0)), bb_miss, {}, bb_cmp, {sp1});

    b.position_at_end(bb_miss);
    Value* is_get = b.build_or(b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_MAP_GET)),
                               b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET)));
    b.build_ret(b.build_select(is_get, imm64(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)),
                               imm64(b, static_cast<int64_t>(BRONZE_ABI_FALSE_BITS))));

    b.position_at_end(bb_cmp);
    Value* slot = b.build_zext_i64(b.build_sub(slot_p1, imm32(b, 1)));
    Value* cand = b.build_load_indexed(Type::i64(), entries_ptr, b.build_shl(slot, imm64(b, 1)), 8,
                                       static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_br_if(b.build_eq(cand, probe_key), bb_hit, {slot}, bb_not_eq, {cand});

    BasicBlock* bb_hit_val = b.append_block("co_hit_val");
    BasicBlock* bb_hit_bool = b.append_block("co_hit_bool");
    b.position_at_end(bb_hit);
    Value* hit_is_get = b.build_or(b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_MAP_GET)),
                                   b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET)));
    b.build_br_if(hit_is_get, bb_hit_val, bb_hit_bool);
    b.position_at_end(bb_hit_val);
    b.build_ret(b.build_load_indexed(Type::i64(), entries_ptr, b.build_add(b.build_shl(hit_slot, imm64(b, 1)), imm64(b, 1)),
                                     8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES)));
    b.position_at_end(bb_hit_bool);
    b.build_ret(imm64(b, static_cast<int64_t>(BRONZE_ABI_TRUE_BITS)));

    b.position_at_end(bb_not_eq);
    b.build_br_if(b.build_ne(is_str, imm32(b, 0)), bb_str_ne, bb_next);

    b.position_at_end(bb_str_ne);
    Value* kstr = b.build_xor(cmp_key, imm64(b, static_cast<int64_t>(kStringTagBits)));
    b.build_br_if(b.build_ult(kstr, imm64(b, kPayloadLimit)), bb_str_k, bb_next);

    b.position_at_end(bb_str_k);
    Value* kkind = b.build_load(Type::i32(), kstr, 0);
    Value* cand_interned = b.build_ne(b.build_and(kkind, imm32(b, BRONZE_ABI_STRING_INTERNED_BIT << 16)), imm32(b, 0));
    Value* both_interned = b.build_and(b.build_ne(key_interned, imm32(b, 0)), cand_interned);
    b.build_br_if(both_interned, bb_next, bb_slow);

    b.position_at_end(bb_next);
    b.build_br(bb_probe, {b.build_and(b.build_add(b_idx, imm32(b, 1)), mask), b.build_add(step, imm32(b, 1))});

    b.position_at_end(bb_slow);
    b.build_ret(b.build_call("bronze_collection_op", Type::i64(), {recv, key, op}));
    fn->rebuild_cfg_predecessors();
}

}  // namespace il2mir
