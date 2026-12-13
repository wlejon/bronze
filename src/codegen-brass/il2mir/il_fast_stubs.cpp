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
constexpr uint64_t kSymbolTagBits = uint64_t{BRONZE_ABI_TAG_SYMBOL} << 48;
constexpr uint64_t kBigIntTagBits = uint64_t{BRONZE_ABI_TAG_BIGINT} << 48;
constexpr uint64_t kPtrTagSpan = uint64_t{4} << 48;  // Tags 0xFFF9..0xFFFC (Object, String, Symbol, BigInt).
constexpr int64_t kPayloadLimit = int64_t{1} << 48;
constexpr int32_t kPlainHeaderLow = (BRONZE_ABI_OBJ_FLAGS_PLAIN << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr int32_t kArrayHeaderLow = (BRONZE_ABI_OBJ_FLAGS_ARRAY << 16) | BRONZE_ABI_TAG_OBJECT;
static_assert(BRONZE_ABI_HDR_SIZE_OFFSET == 4, "hdr word check assumes size immediately follows low header");
constexpr uint64_t kIndexEpochMask = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t kStableIndexBits = 0x0000FFFFFFFFFFFFULL;
constexpr int64_t kCollectionSlotsBytes = 56;
constexpr int32_t kMapHeaderBytes = BRONZE_ABI_PLAIN_OBJECT_BYTES + static_cast<int32_t>(kCollectionSlotsBytes);
constexpr int64_t kMapHeaderWord =
    static_cast<int64_t>((static_cast<uint64_t>(static_cast<uint32_t>(kMapHeaderBytes)) << 32) |
                         static_cast<uint64_t>(static_cast<uint32_t>(kPlainHeaderLow)));
constexpr int32_t kMapHeaderLiveOffset = BRONZE_ABI_MAP_HEADER_INDEX_OFFSET + 8;
constexpr int64_t kOneDoubleBits = 0x3FF0000000000000LL;
constexpr int32_t kMaxApplyArgs = 4;
constexpr int32_t kMaxCollectionProbeSteps = 16;

Value* imm64(Builder& b, int64_t v) { return b.build_iconst_i64(v); }
Value* imm32(Builder& b, int32_t v) { return b.build_iconst_i32(v); }

Value* read_tls(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    return (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                               : b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

// Identical 1-multiply mixer to runtime/map_probe.h so open-addressed bucket
// indices match MapHeader::rehash / setFast / probeEntry bit-for-bit.
Value* build_mix64(Builder& b, Value* x) {
    x = b.build_xor(x, b.build_lshr(x, imm64(b, 32)));
    x = b.build_mul(x, imm64(b, static_cast<int64_t>(0xD6E8FEB86659FD93ULL)));
    return b.build_xor(b.build_lshr(x, imm64(b, 32)), b.build_lshr(x, imm64(b, 16)));
}

// Zero-extended 32-bit specialization of build_mix64 (high 32 bits are 0).
Value* build_mix32(Builder& b, Value* x32) {
    Value* x = b.build_mul(b.build_zext_i64(x32), imm64(b, static_cast<int64_t>(0xD6E8FEB86659FD93ULL)));
    return b.build_xor(b.build_lshr(x, imm64(b, 32)), b.build_lshr(x, imm64(b, 16)));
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
    BasicBlock* bb_len_other = b.append_block("ap_len_other");
    bb_len_other->set_cold();
    BasicBlock* bb_arr_elems = b.append_block("ap_arr_elems");
    BasicBlock* bb_arr_cap = b.append_block("ap_arr_cap");
    BasicBlock* bb_call = b.append_block("ap_call");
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
    Value* shape_ok = b.build_eq(b.build_load(Type::i64(), aptr, BRONZE_ABI_OBJ_SHAPE_OFFSET), arr_shape);
    b.build_br_if(b.build_and(hdr_ok, shape_ok), bb_arr_len, bb_slow);

    b.position_at_end(bb_arr_len);
    Value* len = b.build_load(Type::i32(), aptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET);
    b.build_br_if(b.build_ult(b.build_sub(len, imm32(b, 1)), imm32(b, kMaxApplyArgs)), bb_arr_elems, bb_len_other);

    b.position_at_end(bb_len_other);
    b.build_br_if(b.build_eq(len, imm32(b, 0)), bb_zero, bb_slow);

    b.position_at_end(bb_arr_elems);
    Value* elems_word = b.build_load(Type::i64(), aptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
    Value* elems_ptr = b.build_xor(elems_word, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(elems_ptr, imm64(b, kPayloadLimit)), bb_arr_cap, bb_slow);

    b.position_at_end(bb_arr_cap);
    Value* head = b.build_load(Type::i32(), aptr, BRONZE_ABI_ARRAY_HEAD_OFFSET);
    Value* cap = b.build_load(Type::i32(), aptr, BRONZE_ABI_ARRAY_CAPACITY_OFFSET);
    Value* cap_ok =
        b.build_ule(b.build_add(b.build_zext_i64(head), b.build_zext_i64(len)), b.build_zext_i64(cap));
    b.build_br_if(cap_ok, bb_call, bb_slow);

    b.position_at_end(bb_call);
    Value* fn_ptr = direct_callee(b, recv, len, bb_slow);
    Value* base = b.build_add(elems_ptr, b.build_shl(b.build_zext_i64(head), imm64(b, 3)));
    Value* hole_bits = imm64(b, static_cast<int64_t>(BRONZE_ABI_HOLE_BITS));
    for (int i = 0; i < kMaxApplyArgs; ++i) {
        BasicBlock* cur = b.current_block();
        BasicBlock* bb_store = b.append_block("ap_s" + std::to_string(i));
        b.position_at_end(cur);
        Value* ei = b.build_load(Type::i64(), base, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES) + i * 8);
        b.build_br_if(b.build_eq(ei, hole_bits), bb_slow, bb_store);
        b.position_at_end(bb_store);
        b.build_store(Type::i64(), stack_argv, i * 8, ei);
        if (i + 1 < kMaxApplyArgs) {
            BasicBlock* bb_next = b.append_block("ap_c" + std::to_string(i + 1));
            b.position_at_end(bb_store);
            b.build_br_if(b.build_eq(len, imm32(b, i + 1)), bb_dispatch, bb_next);
            b.position_at_end(bb_next);
        } else {
            b.build_br(bb_dispatch);
        }
    }

    b.position_at_end(bb_dispatch);
    b.build_ret(call_function_code(b, fn_ptr, this_arg, len, stack_argv));

    b.position_at_end(bb_slow);
    b.build_ret(b.build_call("bronze_function_apply", Type::i64(), {recv, this_arg, arg_arr}));
    fn->rebuild_cfg_predecessors();
}

namespace {

// Emits a pointer-tag filter around a GC write barrier for `entries_ptr[entry_idx] = val`.
void emit_entry_write_barrier(Builder& b, Value* entries_ptr, Value* entry_idx, Value* val, BasicBlock* cont,
                              const std::string& name) {
    BasicBlock* cur = b.current_block();
    BasicBlock* bb_wb = b.append_block(name);
    b.position_at_end(cur);
    Value* is_ptr = b.build_ult(b.build_sub(val, imm64(b, static_cast<int64_t>(kObjectTagBits))),
                                imm64(b, static_cast<int64_t>(kPtrTagSpan)));
    b.build_br_if(is_ptr, bb_wb, cont);

    b.position_at_end(bb_wb);
    Value* slot_addr =
        b.build_add(b.build_add(entries_ptr, b.build_shl(entry_idx, imm64(b, 3))),
                    imm64(b, static_cast<int64_t>(BRONZE_ABI_HDR_BYTES)));
    b.build_write_barrier(slot_addr, val);
    b.build_br(cont);
}

struct UsableIndexResult {
    Value* stable = nullptr;
    Value* bucket_count = nullptr;
};

// Verifies relocation-epoch validity and anchor/bucket_count of `map_ptr`'s index.
UsableIndexResult emit_usable_index_check(Builder& b, Value* map_ptr, Value* idx_ptr, Value* tls_base,
                                          BasicBlock* bb_slow, const std::string& prefix) {
    BasicBlock* bb_entry = b.current_block();
    BasicBlock* bb_reloc = b.append_block(prefix + "reloc");
    BasicBlock* bb_reloc_cmp = b.append_block(prefix + "reloc_cmp");
    BasicBlock* bb_anchor = b.append_block(prefix + "anchor");
    BasicBlock* bb_ok = b.append_block(prefix + "idx_ok");

    b.position_at_end(bb_entry);
    Value* idx_epoch = b.build_load(Type::i64(), map_ptr, BRONZE_ABI_MAP_HEADER_INDEX_EPOCH_OFFSET);
    Value* stable = b.build_eq(idx_epoch, imm64(b, static_cast<int64_t>(kStableIndexBits)));
    b.build_br_if(stable, bb_anchor, bb_reloc);

    b.position_at_end(bb_reloc);
    Value* ep_ptr = b.build_load(Type::i64(), tls_base, BRONZE_TLS_RELOCATION_EPOCH_PTR_OFF);
    b.build_br_if(b.build_ne(ep_ptr, imm64(b, 0)), bb_reloc_cmp, bb_slow);

    b.position_at_end(bb_reloc_cmp);
    Value* cur_epoch_bits =
        b.build_and(b.build_load(Type::i64(), ep_ptr, 0), imm64(b, static_cast<int64_t>(kIndexEpochMask)));
    b.build_br_if(b.build_eq(idx_epoch, cur_epoch_bits), bb_anchor, bb_slow);

    b.position_at_end(bb_anchor);
    Value* idx_anchor = b.build_load(Type::i64(), map_ptr, BRONZE_ABI_MAP_HEADER_INDEX_ANCHOR_OFFSET);
    Value* anchor_ok = b.build_eq(idx_anchor, map_ptr);
    Value* idx_bytes = b.build_sub(b.build_load(Type::i32(), idx_ptr, BRONZE_ABI_HDR_SIZE_OFFSET),
                                   imm32(b, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES)));
    Value* bucket_count = b.build_lshr(idx_bytes, imm32(b, 2));
    b.build_br_if(b.build_and(anchor_ok, b.build_ne(bucket_count, imm32(b, 0))), bb_ok, bb_slow);

    b.position_at_end(bb_ok);
    return {stable, bucket_count};
}

void build_collection_stub(Function* fn, bool is_set_stub) {
    Builder b(*fn->parent());
    b.set_function(fn);
    const std::string p = is_set_stub ? "cs_" : "co_";

    BasicBlock* entry = b.append_block("entry");
    Value* recv = b.add_block_param(entry, Type::i64());
    Value* key = b.add_block_param(entry, Type::i64());
    Value* val = is_set_stub ? b.add_block_param(entry, Type::i64()) : nullptr;
    Value* op = b.add_block_param(entry, Type::i32());

    BasicBlock* bb_obj = b.append_block(p + "obj");
    BasicBlock* bb_brand = b.append_block(p + "brand");
    BasicBlock* bb_idx = b.append_block(p + "idx");
    BasicBlock* bb_epoch_chk = b.append_block(p + "epoch");
    BasicBlock* bb_hash = is_set_stub ? b.append_block(p + "hash") : nullptr;
    BasicBlock* bb_hash_weak = is_set_stub ? b.append_block(p + "hash_weak") : nullptr;
    BasicBlock* bb_hash_strong = b.append_block(p + "hash_strong");
    BasicBlock* bb_hash_num = b.append_block(p + "hash_num");
    BasicBlock* bb_hash_num_ok = b.append_block(p + "hash_num_ok");
    BasicBlock* bb_not_num = b.append_block(p + "not_num");
    BasicBlock* bb_hash_ident = b.append_block(p + "hash_id");
    BasicBlock* bb_hash_str = b.append_block(p + "hash_str");
    BasicBlock* bb_str_hashed = b.append_block(p + "str_hashed");
    BasicBlock* bb_probe_init = b.append_block(p + "probe_init");
    Value* key_hash = b.add_block_param(bb_probe_init, Type::i64());
    Value* is_str = b.add_block_param(bb_probe_init, Type::i32());
    Value* key_interned = b.add_block_param(bb_probe_init, Type::i32());
    Value* key_raw_hash = b.add_block_param(bb_probe_init, Type::i32());
    Value* key_addr_hashed = is_set_stub ? b.add_block_param(bb_probe_init, Type::i32()) : nullptr;
    Value* probe_key = b.add_block_param(bb_probe_init, Type::i64());
    BasicBlock* bb_probe = b.append_block(p + "probe");
    Value* b_idx = b.add_block_param(bb_probe, Type::i32());
    Value* step = b.add_block_param(bb_probe, Type::i32());
    BasicBlock* bb_bucket = b.append_block(p + "bucket");
    BasicBlock* bb_cmp = b.append_block(p + "cmp");
    Value* slot_p1 = b.add_block_param(bb_cmp, Type::i32());
    BasicBlock* bb_miss = b.append_block(p + (is_set_stub ? "insert" : "miss"));
    Value* miss_b_idx = is_set_stub ? b.add_block_param(bb_miss, Type::i32()) : nullptr;
    BasicBlock* bb_hit = b.append_block(p + "hit");
    Value* hit_slot = b.add_block_param(bb_hit, Type::i64());
    Value* hit_entries_ptr = is_set_stub ? nullptr : b.add_block_param(bb_hit, Type::i64());
    BasicBlock* bb_not_eq = b.append_block(p + "noteq");
    Value* cmp_key = b.add_block_param(bb_not_eq, Type::i64());
    BasicBlock* bb_str_ne = b.append_block(p + "strne");
    BasicBlock* bb_str_k = b.append_block(p + "strk");
    BasicBlock* bb_str_k_intern = b.append_block(p + "strki");
    BasicBlock* bb_next = b.append_block(p + "next");
    BasicBlock* bb_slow = b.append_block(p + "slow");
    bb_slow->set_cold();

    auto jump_probe_init = [&](Value* hash, Value* is_s, Value* interned, Value* raw_h, Value* addr_hashed,
                               Value* pkey) {
        if (is_set_stub) {
            b.build_br(bb_probe_init, {hash, is_s, interned, raw_h, addr_hashed, pkey});
        } else {
            b.build_br(bb_probe_init, {hash, is_s, interned, raw_h, pkey});
        }
    };

    b.position_at_end(entry);
    Value* ptr = b.build_xor(recv, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* op_idx = is_set_stub ? b.build_sub(op, imm32(b, BRONZE_ABI_COLLECTION_MAP_SET)) : nullptr;
    Value* op_ok = is_set_stub
        ? b.build_ule(op_idx, imm32(b, BRONZE_ABI_COLLECTION_WEAKSET_ADD - BRONZE_ABI_COLLECTION_MAP_SET))
        : b.build_ule(op, imm32(b, BRONZE_ABI_COLLECTION_SET_HAS));
    Value* in_range = b.build_and(op_ok, b.build_ult(ptr, imm64(b, kPayloadLimit)));
    b.build_br_if(in_range, bb_obj, bb_slow);

    b.position_at_end(bb_obj);
    Value* hdr_ok = b.build_eq(b.build_load(Type::i64(), ptr, 0), imm64(b, kMapHeaderWord));
    b.build_br_if(hdr_ok, bb_brand, bb_slow);

    b.position_at_end(bb_brand);
    Value* tls_base = read_tls(b);
    Value* brand = b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_BRAND_OFFSET);
    Value* is_weak = nullptr;
    Value* is_set = nullptr;
    Value* key_obj = nullptr;
    if (is_set_stub) {
        is_weak = b.build_uge(op_idx, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_SET - BRONZE_ABI_COLLECTION_MAP_SET));
        is_set = b.build_ne(b.build_and(op_idx, imm32(b, 1)), imm32(b, 0));
        Value* expected = b.build_load_indexed(Type::i64(), tls_base, b.build_zext_i64(op_idx), 8,
                                               BRONZE_TLS_COLLECTION_BRANDS_OFF);
        key_obj = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kObjectTagBits))),
                              imm64(b, kPayloadLimit));
        Value* brand_ok = b.build_and(b.build_ne(brand, imm64(b, 0)), b.build_eq(brand, expected));
        Value* key_ok = b.build_select(is_weak, key_obj, imm32(b, 1));
        b.build_br_if(b.build_and(brand_ok, key_ok), bb_idx, bb_slow);
    } else {
        Value* strong_cls = b.build_select(b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_SET_HAS)),
                                           imm64(b, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_SET),
                                           imm64(b, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_MAP));
        Value* expected_strong = b.build_load(Type::i64(), b.build_add(tls_base, strong_cls), 0);
        Value* strong_ok = b.build_and(b.build_ne(brand, imm64(b, 0)), b.build_eq(brand, expected_strong));
        b.build_br_if(strong_ok, bb_idx, bb_slow);
    }

    b.position_at_end(bb_idx);
    Value* idx_ptr = b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_INDEX_OFFSET),
                                 imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* entries_ptr_hdr = nullptr;
    Value* ptrs_ok = b.build_ult(idx_ptr, imm64(b, kPayloadLimit));
    if (is_set_stub) {
        entries_ptr_hdr = b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_ENTRIES_OFFSET),
                                      imm64(b, static_cast<int64_t>(kObjectTagBits)));
        ptrs_ok = b.build_and(ptrs_ok, b.build_ult(entries_ptr_hdr, imm64(b, kPayloadLimit)));
    }
    b.build_br_if(ptrs_ok, bb_epoch_chk, bb_slow);

    b.position_at_end(bb_epoch_chk);
    UsableIndexResult idx_chk = emit_usable_index_check(b, ptr, idx_ptr, tls_base, bb_slow, p);
    Value* stable = idx_chk.stable;
    Value* bucket_count = idx_chk.bucket_count;

    if (is_set_stub) {
        b.build_br(bb_hash);
        b.position_at_end(bb_hash);
        b.build_br_if(is_weak, bb_hash_weak, bb_hash_strong);
        b.position_at_end(bb_hash_weak);
        jump_probe_init(build_mix64(b, key), imm32(b, 0), imm32(b, 0), imm32(b, 0), imm32(b, 1), key);
    } else {
        b.build_br(bb_hash_strong);
    }

    // String keys first: Strings dominate strong Map/Set lookups in JS bundles.
    b.position_at_end(bb_hash_strong);
    Value* sptr = b.build_xor(key, imm64(b, static_cast<int64_t>(kStringTagBits)));
    b.build_br_if(b.build_ult(sptr, imm64(b, kPayloadLimit)), bb_hash_str, bb_not_num);

    b.position_at_end(bb_hash_str);
    Value* sflags = b.build_load(Type::i32(), sptr, BRONZE_ABI_STRING_FLAGS_OFFSET);
    Value* has_hash = b.build_ne(b.build_and(sflags, imm32(b, BRONZE_ABI_STRING_HASHED_BIT)), imm32(b, 0));
    b.build_br_if(has_hash, bb_str_hashed, bb_slow);

    b.position_at_end(bb_str_hashed);
    Value* sraw_hash = b.build_and(sflags, imm32(b, static_cast<int32_t>(BRONZE_ABI_STRING_HASH_MASK)));
    Value* shash = build_mix32(b, sraw_hash);
    Value* skind = b.build_load(Type::i32(), sptr, 0);
    Value* key_is_interned =
        b.build_ne(b.build_and(skind, imm32(b, BRONZE_ABI_STRING_INTERNED_BIT << 16)), imm32(b, 0));
    jump_probe_init(shash, imm32(b, 1), key_is_interned, sraw_hash, imm32(b, 0), key);

    b.position_at_end(bb_not_num);
    Value* is_num = b.build_ule(key, imm64(b, static_cast<int64_t>(BRONZE_ABI_NUMBER_MAX_BITS)));
    b.build_br_if(is_num, bb_hash_num, bb_hash_ident);

    b.position_at_end(bb_hash_num);
    Value* is_nan = b.build_ugt(b.build_shl(key, imm64(b, 1)), imm64(b, static_cast<int64_t>(0xFFE0000000000000ULL)));
    b.build_br_if(is_nan, bb_slow, bb_hash_num_ok);

    b.position_at_end(bb_hash_num_ok);
    Value* norm_key =
        b.build_select(b.build_eq(key, imm64(b, static_cast<int64_t>(0x8000000000000000ULL))), imm64(b, 0), key);
    jump_probe_init(build_mix64(b, norm_key), imm32(b, 0), imm32(b, 0), imm32(b, 0), imm32(b, 0), norm_key);

    b.position_at_end(bb_hash_ident);
    Value* is_big = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kBigIntTagBits))),
                                imm64(b, kPayloadLimit));
    BasicBlock* bb_ident_hash = b.append_block(p + "ident_ok");
    b.position_at_end(bb_hash_ident);
    b.build_br_if(is_big, bb_slow, bb_ident_hash);
    b.position_at_end(bb_ident_hash);
    Value* ident_addr_hashed = imm32(b, 0);
    if (is_set_stub) {
        Value* is_obj = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kObjectTagBits))),
                                    imm64(b, kPayloadLimit));
        Value* is_sym = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kSymbolTagBits))),
                                    imm64(b, kPayloadLimit));
        ident_addr_hashed = b.build_or(is_obj, is_sym);
    }
    jump_probe_init(build_mix64(b, key), imm32(b, 0), imm32(b, 0), imm32(b, 0), ident_addr_hashed, key);

    b.position_at_end(bb_probe_init);
    Value* mask = b.build_sub(bucket_count, imm32(b, 1));
    Value* start_b = b.build_and(b.build_trunc_i32(key_hash), mask);
    Value* probe_entries_ptr = is_set_stub
        ? entries_ptr_hdr
        : b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_ENTRIES_OFFSET),
                      imm64(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br(bb_probe, {start_b, imm32(b, 0)});

    b.position_at_end(bb_probe);
    b.build_br_if(b.build_ult(step, imm32(b, kMaxCollectionProbeSteps)), bb_bucket, bb_slow);

    b.position_at_end(bb_bucket);
    Value* sp1 = b.build_load_indexed(Type::i32(), idx_ptr, b.build_zext_i64(b_idx), 4,
                                      static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    if (is_set_stub) {
        b.build_br_if(b.build_eq(sp1, imm32(b, 0)), bb_miss, {b_idx}, bb_cmp, {sp1});
    } else {
        b.build_br_if(b.build_eq(sp1, imm32(b, 0)), bb_miss, {}, bb_cmp, {sp1});
    }

    b.position_at_end(bb_cmp);
    Value* slot = b.build_zext_i64(b.build_sub(slot_p1, imm32(b, 1)));
    Value* cmp_entries = probe_entries_ptr;
    Value* cand = b.build_load_indexed(Type::i64(), cmp_entries, b.build_shl(slot, imm64(b, 1)), 8,
                                       static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    if (is_set_stub) {
        b.build_br_if(b.build_eq(cand, probe_key), bb_hit, {slot}, bb_not_eq, {cand});
    } else {
        b.build_br_if(b.build_eq(cand, probe_key), bb_hit, {slot, cmp_entries}, bb_not_eq, {cand});
    }

    b.position_at_end(bb_not_eq);
    b.build_br_if(b.build_ne(is_str, imm32(b, 0)), bb_str_ne, bb_next);

    b.position_at_end(bb_str_ne);
    Value* kstr = b.build_xor(cmp_key, imm64(b, static_cast<int64_t>(kStringTagBits)));
    b.build_br_if(b.build_ult(kstr, imm64(b, kPayloadLimit)), bb_str_k, bb_next);

    b.position_at_end(bb_str_k);
    Value* kflags = b.build_load(Type::i32(), kstr, BRONZE_ABI_STRING_FLAGS_OFFSET);
    Value* k_hashed = b.build_ne(b.build_and(kflags, imm32(b, BRONZE_ABI_STRING_HASHED_BIT)), imm32(b, 0));
    Value* khash = b.build_and(kflags, imm32(b, static_cast<int32_t>(BRONZE_ABI_STRING_HASH_MASK)));
    Value* hash_diff = b.build_and(k_hashed, b.build_ne(khash, key_raw_hash));
    b.build_br_if(hash_diff, bb_next, bb_str_k_intern);

    b.position_at_end(bb_str_k_intern);
    Value* kkind = b.build_load(Type::i32(), kstr, 0);
    Value* cand_interned = b.build_ne(b.build_and(kkind, imm32(b, BRONZE_ABI_STRING_INTERNED_BIT << 16)), imm32(b, 0));
    Value* both_interned = b.build_and(b.build_ne(key_interned, imm32(b, 0)), cand_interned);
    b.build_br_if(both_interned, bb_next, bb_slow);

    b.position_at_end(bb_next);
    b.build_br(bb_probe, {b.build_and(b.build_add(b_idx, imm32(b, 1)), mask), b.build_add(step, imm32(b, 1))});

    if (!is_set_stub) {
        b.position_at_end(bb_miss);
        Value* is_get = b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_MAP_GET));
        b.build_ret(b.build_select(is_get, imm64(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)),
                                   imm64(b, static_cast<int64_t>(BRONZE_ABI_FALSE_BITS))));

        BasicBlock* bb_hit_val = b.append_block("co_hit_val");
        BasicBlock* bb_hit_bool = b.append_block("co_hit_bool");
        b.position_at_end(bb_hit);
        Value* hit_is_get = b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_MAP_GET));
        b.build_br_if(hit_is_get, bb_hit_val, bb_hit_bool);
        b.position_at_end(bb_hit_val);
        b.build_ret(b.build_load_indexed(Type::i64(), hit_entries_ptr,
                                         b.build_add(b.build_shl(hit_slot, imm64(b, 1)), imm64(b, 1)),
                                         8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES)));
        b.position_at_end(bb_hit_bool);
        b.build_ret(imm64(b, static_cast<int64_t>(BRONZE_ABI_TRUE_BITS)));

        b.position_at_end(bb_slow);
        b.build_ret(b.build_call("bronze_collection_op", Type::i64(), {recv, key, op}));
        fn->rebuild_cfg_predecessors();
        return;
    }

    Value* entries_ptr = entries_ptr_hdr;

    // Set/add hit: Set/WeakSet needs no store (key is already in both slots); Map/WeakMap overwrites value + WB.
    BasicBlock* bb_hit_set = b.append_block("cs_hit_set");
    BasicBlock* bb_hit_map = b.append_block("cs_hit_map");
    BasicBlock* bb_hit_done = b.append_block("cs_hit_done");
    b.position_at_end(bb_hit);
    b.build_br_if(is_set, bb_hit_set, bb_hit_map);
    b.position_at_end(bb_hit_set);
    b.build_ret(recv);

    b.position_at_end(bb_hit_map);
    Value* hit_val_idx = b.build_add(b.build_shl(hit_slot, imm64(b, 1)), imm64(b, 1));
    b.build_store_indexed(Type::i64(), entries_ptr, hit_val_idx, 8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES), val);
    emit_entry_write_barrier(b, entries_ptr, hit_val_idx, val, bb_hit_done, "cs_hit_wb");
    b.position_at_end(bb_hit_done);
    b.build_ret(recv);

    // Set/add insert: perform capacity and relocation-epoch fallback checks before mutating any state.
    BasicBlock* bb_ins_epoch_chk = b.append_block("cs_ins_epoch_chk");
    BasicBlock* bb_ins_epoch = b.append_block("cs_ins_epoch");
    BasicBlock* bb_ins_young = b.append_block("cs_ins_young");
    BasicBlock* bb_ins_set_epoch = b.append_block("cs_ins_set_epoch");
    BasicBlock* bb_ins_write_epoch = b.append_block("cs_ins_write_epoch");
    BasicBlock* bb_ins_commit = b.append_block("cs_ins_commit");
    BasicBlock* bb_ins_wb_val_chk = b.append_block("cs_ins_wb_val_chk");
    BasicBlock* bb_ins_done = b.append_block("cs_ins_done");

    b.position_at_end(bb_miss);
    Value* used_f64 = b.build_bitcast_f64_i64(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_USED_OFFSET));
    Value* used = b.build_fptosi_i32(used_f64);
    Value* entries_sz = b.build_load(Type::i32(), entries_ptr, BRONZE_ABI_HDR_SIZE_OFFSET);
    Value* cap = b.build_lshr(b.build_sub(entries_sz, imm32(b, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES))), imm32(b, 4));
    b.build_br_if(b.build_ult(used, cap), bb_ins_epoch_chk, bb_slow);

    b.position_at_end(bb_ins_epoch_chk);
    b.build_br_if(b.build_and(stable, key_addr_hashed), bb_ins_epoch, bb_ins_commit);

    b.position_at_end(bb_ins_epoch);
    Value* young_base = b.build_load(Type::i64(), tls_base, BRONZE_TLS_YOUNG_BASE_OFF);
    Value* young_span = b.build_load(Type::i64(), tls_base, BRONZE_TLS_YOUNG_SPAN_OFF);
    b.build_br_if(b.build_ne(young_span, imm64(b, 0)), bb_ins_young, bb_slow);

    b.position_at_end(bb_ins_young);
    Value* key_ptr = b.build_and(probe_key, imm64(b, static_cast<int64_t>(BRONZE_ABI_VALUE_PAYLOAD_MASK)));
    Value* key_is_young = b.build_ult(b.build_sub(key_ptr, young_base), young_span);
    b.build_br_if(key_is_young, bb_ins_set_epoch, bb_ins_commit);

    b.position_at_end(bb_ins_set_epoch);
    Value* ins_ep_ptr = b.build_load(Type::i64(), tls_base, BRONZE_TLS_RELOCATION_EPOCH_PTR_OFF);
    b.build_br_if(b.build_ne(ins_ep_ptr, imm64(b, 0)), bb_ins_write_epoch, bb_slow);

    b.position_at_end(bb_ins_write_epoch);
    Value* ins_cur_ep =
        b.build_and(b.build_load(Type::i64(), ins_ep_ptr, 0), imm64(b, static_cast<int64_t>(kIndexEpochMask)));
    b.build_store(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_INDEX_EPOCH_OFFSET, ins_cur_ep);
    b.build_br(bb_ins_commit);

    b.position_at_end(bb_ins_commit);
    Value* used64 = b.build_zext_i64(used);
    Value* key_idx = b.build_shl(used64, imm64(b, 1));
    Value* val_idx = b.build_add(key_idx, imm64(b, 1));
    Value* store_val = b.build_select(is_set, probe_key, val);
    b.build_store_indexed(Type::i64(), entries_ptr, key_idx, 8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES), probe_key);
    b.build_store_indexed(Type::i64(), entries_ptr, val_idx, 8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES), store_val);
    Value* one_f64 = b.build_bitcast_f64_i64(imm64(b, kOneDoubleBits));
    Value* next_used = b.build_bitcast_i64_f64(b.build_fadd(used_f64, one_f64));
    b.build_store(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_USED_OFFSET, next_used);
    Value* live_f64 = b.build_bitcast_f64_i64(b.build_load(Type::i64(), ptr, kMapHeaderLiveOffset));
    Value* next_live = b.build_bitcast_i64_f64(b.build_fadd(live_f64, one_f64));
    b.build_store(Type::i64(), ptr, kMapHeaderLiveOffset, next_live);
    b.build_store_indexed(Type::i32(), idx_ptr, b.build_zext_i64(miss_b_idx), 4,
                          static_cast<int32_t>(BRONZE_ABI_HDR_BYTES), b.build_add(used, imm32(b, 1)));
    emit_entry_write_barrier(b, entries_ptr, key_idx, probe_key, bb_ins_wb_val_chk, "cs_ins_wb_key");

    b.position_at_end(bb_ins_wb_val_chk);
    emit_entry_write_barrier(b, entries_ptr, val_idx, store_val, bb_ins_done, "cs_ins_wb_val");

    b.position_at_end(bb_ins_done);
    b.build_ret(recv);

    b.position_at_end(bb_slow);
    b.build_ret(b.build_call("bronze_collection_set", Type::i64(), {recv, key, val, op}));
    fn->rebuild_cfg_predecessors();
}

void build_weak_collection_impl(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    const std::string p = "wk_";

    BasicBlock* entry = b.append_block("entry");
    Value* recv = b.add_block_param(entry, Type::i64());
    Value* key = b.add_block_param(entry, Type::i64());
    Value* op = b.add_block_param(entry, Type::i32());

    BasicBlock* bb_obj = b.append_block(p + "obj");
    BasicBlock* bb_brand = b.append_block(p + "brand");
    BasicBlock* bb_idx = b.append_block(p + "idx");
    BasicBlock* bb_epoch = b.append_block(p + "epoch");
    BasicBlock* bb_probe_init = b.append_block(p + "probe_init");
    BasicBlock* bb_probe = b.append_block(p + "probe");
    Value* b_idx = b.add_block_param(bb_probe, Type::i32());
    Value* step = b.add_block_param(bb_probe, Type::i32());
    BasicBlock* bb_bucket = b.append_block(p + "bucket");
    BasicBlock* bb_cmp = b.append_block(p + "cmp");
    Value* slot_p1 = b.add_block_param(bb_cmp, Type::i32());
    BasicBlock* bb_miss = b.append_block(p + "miss");
    BasicBlock* bb_hit = b.append_block(p + "hit");
    Value* hit_slot = b.add_block_param(bb_hit, Type::i64());
    Value* hit_entries = b.add_block_param(bb_hit, Type::i64());
    BasicBlock* bb_hit_val = b.append_block(p + "hit_val");
    BasicBlock* bb_hit_bool = b.append_block(p + "hit_bool");
    BasicBlock* bb_next = b.append_block(p + "next");
    BasicBlock* bb_slow = b.append_block(p + "slow");
    bb_slow->set_cold();

    b.position_at_end(entry);
    Value* ptr = b.build_xor(recv, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* key_obj = b.build_ult(b.build_xor(key, imm64(b, static_cast<int64_t>(kObjectTagBits))),
                                 imm64(b, kPayloadLimit));
    Value* op_idx = b.build_sub(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET));
    Value* op_ok = b.build_ule(op_idx, imm32(b, BRONZE_ABI_COLLECTION_WEAK_HAS - BRONZE_ABI_COLLECTION_WEAKMAP_GET));
    Value* entry_ok = b.build_and(op_ok, b.build_and(key_obj, b.build_ult(ptr, imm64(b, kPayloadLimit))));
    b.build_br_if(entry_ok, bb_obj, bb_slow);

    b.position_at_end(bb_obj);
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), ptr, 0), imm64(b, kMapHeaderWord)), bb_brand, bb_slow);

    b.position_at_end(bb_brand);
    Value* tls_base = read_tls(b);
    Value* brand = b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_BRAND_OFFSET);
    Value* wm_brand =
        b.build_load(Type::i64(), tls_base, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_WEAKMAP);
    Value* ws_brand =
        b.build_load(Type::i64(), tls_base, BRONZE_TLS_COLLECTION_BRANDS_OFF + 8 * BRONZE_ABI_COLLECTION_WEAKSET);
    Value* wm_ok = b.build_eq(brand, wm_brand);
    Value* brand_match = b.build_select(b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET)), wm_ok,
                                        b.build_or(wm_ok, b.build_eq(brand, ws_brand)));
    b.build_br_if(b.build_and(b.build_ne(brand, imm64(b, 0)), brand_match), bb_idx, bb_slow);

    b.position_at_end(bb_idx);
    Value* idx_ptr = b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_INDEX_OFFSET),
                                 imm64(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(idx_ptr, imm64(b, kPayloadLimit)), bb_epoch, bb_slow);

    b.position_at_end(bb_epoch);
    UsableIndexResult idx_chk = emit_usable_index_check(b, ptr, idx_ptr, tls_base, bb_slow, p);
    b.build_br(bb_probe_init);

    b.position_at_end(bb_probe_init);
    Value* mask = b.build_sub(idx_chk.bucket_count, imm32(b, 1));
    Value* start_b = b.build_and(b.build_trunc_i32(build_mix64(b, key)), mask);
    b.build_br(bb_probe, {start_b, imm32(b, 0)});

    b.position_at_end(bb_probe);
    b.build_br_if(b.build_ult(step, imm32(b, kMaxCollectionProbeSteps)), bb_bucket, bb_slow);

    b.position_at_end(bb_bucket);
    Value* sp1 = b.build_load_indexed(Type::i32(), idx_ptr, b.build_zext_i64(b_idx), 4,
                                      static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_br_if(b.build_eq(sp1, imm32(b, 0)), bb_miss, {}, bb_cmp, {sp1});

    b.position_at_end(bb_cmp);
    Value* slot = b.build_zext_i64(b.build_sub(slot_p1, imm32(b, 1)));
    Value* entries_ptr = b.build_xor(b.build_load(Type::i64(), ptr, BRONZE_ABI_MAP_HEADER_ENTRIES_OFFSET),
                                     imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* cand = b.build_load_indexed(Type::i64(), entries_ptr, b.build_shl(slot, imm64(b, 1)), 8,
                                       static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_br_if(b.build_eq(cand, key), bb_hit, {slot, entries_ptr}, bb_next, {});

    b.position_at_end(bb_next);
    b.build_br(bb_probe, {b.build_and(b.build_add(b_idx, imm32(b, 1)), mask), b.build_add(step, imm32(b, 1))});

    b.position_at_end(bb_miss);
    Value* is_get = b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET));
    b.build_ret(b.build_select(is_get, imm64(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)),
                               imm64(b, static_cast<int64_t>(BRONZE_ABI_FALSE_BITS))));

    b.position_at_end(bb_hit);
    Value* hit_is_get = b.build_eq(op, imm32(b, BRONZE_ABI_COLLECTION_WEAKMAP_GET));
    b.build_br_if(hit_is_get, bb_hit_val, bb_hit_bool);

    b.position_at_end(bb_hit_val);
    b.build_ret(b.build_load_indexed(Type::i64(), hit_entries,
                                     b.build_add(b.build_shl(hit_slot, imm64(b, 1)), imm64(b, 1)),
                                     8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES)));

    b.position_at_end(bb_hit_bool);
    b.build_ret(imm64(b, static_cast<int64_t>(BRONZE_ABI_TRUE_BITS)));

    b.position_at_end(bb_slow);
    b.build_ret(b.build_call("bronze_collection_op", Type::i64(), {recv, key, op}));
    fn->rebuild_cfg_predecessors();
}

void build_private_stub(Function* fn, bool is_set) {
    Builder b(*fn->parent());
    b.set_function(fn);
    const std::string p = is_set ? "ps_" : "pg_";

    BasicBlock* entry = b.append_block("entry");
    Value* table = b.add_block_param(entry, Type::i64());
    Value* obj = b.add_block_param(entry, Type::i64());
    Value* val = is_set ? b.add_block_param(entry, Type::i64()) : nullptr;
    Value* key_id = b.add_block_param(entry, Type::i32());

    BasicBlock* bb_obj = b.append_block(p + "obj");
    BasicBlock* bb_idx = b.append_block(p + "idx");
    BasicBlock* bb_epoch = b.append_block(p + "epoch");
    BasicBlock* bb_probe_init = b.append_block(p + "probe_init");
    BasicBlock* bb_probe = b.append_block(p + "probe");
    Value* b_idx = b.add_block_param(bb_probe, Type::i32());
    Value* step = b.add_block_param(bb_probe, Type::i32());
    BasicBlock* bb_bucket = b.append_block(p + "bucket");
    BasicBlock* bb_cmp = b.append_block(p + "cmp");
    Value* slot_p1 = b.add_block_param(bb_cmp, Type::i32());
    BasicBlock* bb_hit = b.append_block(p + "hit");
    Value* hit_slot = b.add_block_param(bb_hit, Type::i64());
    BasicBlock* bb_next = b.append_block(p + "next");
    BasicBlock* bb_done = is_set ? b.append_block(p + "done") : nullptr;
    BasicBlock* bb_slow = b.append_block(p + "slow");
    bb_slow->set_cold();

    b.position_at_end(entry);
    Value* tptr = b.build_xor(table, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* optr = b.build_xor(obj, imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* both_obj = b.build_and(b.build_ult(tptr, imm64(b, kPayloadLimit)), b.build_ult(optr, imm64(b, kPayloadLimit)));
    b.build_br_if(both_obj, bb_obj, bb_slow);

    b.position_at_end(bb_obj);
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), tptr, 0), imm64(b, kMapHeaderWord)), bb_idx, bb_slow);

    b.position_at_end(bb_idx);
    Value* idx_ptr = b.build_xor(b.build_load(Type::i64(), tptr, BRONZE_ABI_MAP_HEADER_INDEX_OFFSET),
                                 imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* entries_ptr = b.build_xor(b.build_load(Type::i64(), tptr, BRONZE_ABI_MAP_HEADER_ENTRIES_OFFSET),
                                     imm64(b, static_cast<int64_t>(kObjectTagBits)));
    Value* ptrs_ok = b.build_and(b.build_ult(idx_ptr, imm64(b, kPayloadLimit)),
                                 b.build_ult(entries_ptr, imm64(b, kPayloadLimit)));
    b.build_br_if(ptrs_ok, bb_epoch, bb_slow);

    b.position_at_end(bb_epoch);
    Value* tls_base = read_tls(b);
    UsableIndexResult idx_chk = emit_usable_index_check(b, tptr, idx_ptr, tls_base, bb_slow, p);
    b.build_br(bb_probe_init);

    b.position_at_end(bb_probe_init);
    Value* mask = b.build_sub(idx_chk.bucket_count, imm32(b, 1));
    Value* start_b = b.build_and(b.build_trunc_i32(build_mix64(b, obj)), mask);
    b.build_br(bb_probe, {start_b, imm32(b, 0)});

    b.position_at_end(bb_probe);
    b.build_br_if(b.build_ult(step, imm32(b, kMaxCollectionProbeSteps)), bb_bucket, bb_slow);

    b.position_at_end(bb_bucket);
    Value* sp1 = b.build_load_indexed(Type::i32(), idx_ptr, b.build_zext_i64(b_idx), 4,
                                      static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_br_if(b.build_eq(sp1, imm32(b, 0)), bb_slow, {}, bb_cmp, {sp1});

    b.position_at_end(bb_cmp);
    Value* slot = b.build_zext_i64(b.build_sub(slot_p1, imm32(b, 1)));
    Value* cand = b.build_load_indexed(Type::i64(), entries_ptr, b.build_shl(slot, imm64(b, 1)), 8,
                                       static_cast<int32_t>(BRONZE_ABI_HDR_BYTES));
    b.build_br_if(b.build_eq(cand, obj), bb_hit, {slot}, bb_next, {});

    b.position_at_end(bb_next);
    b.build_br(bb_probe, {b.build_and(b.build_add(b_idx, imm32(b, 1)), mask), b.build_add(step, imm32(b, 1))});

    b.position_at_end(bb_hit);
    Value* val_idx = b.build_add(b.build_shl(hit_slot, imm64(b, 1)), imm64(b, 1));
    if (!is_set) {
        b.build_ret(b.build_load_indexed(Type::i64(), entries_ptr, val_idx, 8,
                                         static_cast<int32_t>(BRONZE_ABI_HDR_BYTES)));
    } else {
        b.build_store_indexed(Type::i64(), entries_ptr, val_idx, 8, static_cast<int32_t>(BRONZE_ABI_HDR_BYTES), val);
        emit_entry_write_barrier(b, entries_ptr, val_idx, val, bb_done, "ps_priv_wb");
        b.position_at_end(bb_done);
        b.build_ret_void();
    }

    b.position_at_end(bb_slow);
    if (!is_set) {
        b.build_ret(b.build_call("bronze_private_get", Type::i64(), {table, obj, key_id}));
    } else {
        b.build_call("bronze_private_set", Type::void_type(), {table, obj, val, key_id});
        b.build_ret_void();
    }
    fn->rebuild_cfg_predecessors();
}

}  // namespace

void build_collection_op_stub(Function* fn) { build_collection_stub(fn, /*is_set_stub=*/false); }

void build_weak_collection_op_stub(Function* fn) { build_weak_collection_impl(fn); }

void build_collection_set_stub(Function* fn) { build_collection_stub(fn, /*is_set_stub=*/true); }

void build_private_get_stub(Function* fn) { build_private_stub(fn, /*is_set=*/false); }

void build_private_set_stub(Function* fn) { build_private_stub(fn, /*is_set=*/true); }

void build_write_barrier_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);

    BasicBlock* entry = b.append_block("entry");
    Value* obj = b.add_block_param(entry, Type::i64());
    Value* val = b.add_block_param(entry, Type::i64());

    BasicBlock* wb_call = b.append_block("wb_call");
    wb_call->set_cold();
    BasicBlock* wb_ret = b.append_block("wb_ret");

    b.position_at_end(entry);
    Value* tls = read_tls(b);
    Value* val_addr = b.build_and(val, imm64(b, static_cast<int64_t>(BRONZE_ABI_VALUE_PAYLOAD_MASK)));
    Value* vbase = b.build_load(Type::i64(), tls, BRONZE_TLS_BARRIER_VAL_BASE_OFF);
    Value* vspan = b.build_load(Type::i64(), tls, BRONZE_TLS_BARRIER_VAL_SPAN_OFF);
    b.build_br_if(b.build_ult(b.build_sub(val_addr, vbase), vspan), wb_call, wb_ret);

    b.position_at_end(wb_ret);
    b.build_ret_void();

    b.position_at_end(wb_call);
    b.build_call("brass_gc_write_barrier", Type::void_type(), {obj, val});
    b.build_ret_void();
    fn->rebuild_cfg_predecessors();
}

}  // namespace il2mir
