// Compact inline TypedArray (Uint8/Uint8Clamped/Float32/Float64) and Latin-1
// string element fast paths (extracted from il_elem_lowering.cpp to keep both
// units compact and well under 1,000 lines).

#include "il_abi.h"
#include "il_lowering_ops.h"
#include "il_prop_stubs.h"
#include "il_property.h"

#include <brass/mir/function.hpp>
#include <brass/mir/module.hpp>

#include <string>

namespace il2mir {

namespace {

Value* iconst(Builder& b, uint64_t v) { return b.build_iconst_i64(static_cast<int64_t>(v)); }

Value* boxed_key(Builder& b, Value* index) {
    if (index->type() == Type::i32()) return b.build_bitcast_i64_f64(b.build_sitofp_f64_i32(index));
    if (index->type() == Type::f64()) return box_f64_bits(b, index);
    return index;
}

}  // namespace

void PropertyLoweringHelper::lower_view_get_fast(Builder& b, Value* obj, Value* ptr, Value* idx32, Value* index,
                                                 BasicBlock* bb_merge, const std::string& prefix) {
    BasicBlock* at = b.current_block();
    BasicBlock* bb_in = b.append_block(prefix + "_vin");
    BasicBlock* bb_u8 = b.append_block(prefix + "_u8");
    BasicBlock* bb_not_u8 = b.append_block(prefix + "_nu8");
    BasicBlock* bb_f32 = b.append_block(prefix + "_f32");
    BasicBlock* bb_not_f32 = b.append_block(prefix + "_nf32");
    BasicBlock* bb_f64 = b.append_block(prefix + "_f64");
    BasicBlock* stub = b.append_block(prefix + "_vstub");
    stub->set_cold();

    b.position_at_end(at);
    Value* vlen = with_alias_class(b.build_load(Type::i32(), ptr, BRONZE_ABI_TA_LENGTH_OFFSET),
                                   kTypedArrayHeaderAliasClass);
    b.build_br_if(b.build_ult(idx32, vlen), bb_in, stub);

    b.position_at_end(bb_in);
    Value* kind = with_alias_class(b.build_load(Type::i32(), ptr, BRONZE_ABI_TA_KIND_OFFSET),
                                   kTypedArrayHeaderAliasClass);
    Value* data = view_data(b, ptr);
    Value* idx64 = b.build_zext_i64(idx32);
    Value* is_u8 = b.build_or(b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_UINT8)),
                              b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_UINT8CLAMPED)));
    b.build_br_if(is_u8, bb_u8, bb_not_u8);

    b.position_at_end(bb_u8);
    {
        Value* v = view_element_load(b, data, idx64, BRONZE_ABI_TA_KIND_UINT8);
        b.build_br(bb_merge, {b.build_bitcast_i64_f64(b.build_sitofp_f64_i32(v))});
    }

    b.position_at_end(bb_not_u8);
    b.build_br_if(b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_FLOAT32)), bb_f32, bb_not_f32);

    b.position_at_end(bb_f32);
    {
        Value* v = view_element_load(b, data, idx64, BRONZE_ABI_TA_KIND_FLOAT32);
        b.build_br(bb_merge, {box_f64_bits(b, v)});
    }

    b.position_at_end(bb_not_f32);
    b.build_br_if(b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_FLOAT64)), bb_f64, stub);

    b.position_at_end(bb_f64);
    {
        Value* v = view_element_load(b, data, idx64, BRONZE_ABI_TA_KIND_FLOAT64);
        b.build_br(bb_merge, {box_f64_bits(b, v)});
    }

    b.position_at_end(stub);
    b.build_br(bb_merge, {b.build_call(stub_sym(kViewGetStub), Type::i64(), {obj, idx32, boxed_key(b, index)})});
}

void PropertyLoweringHelper::lower_view_set_fast(Builder& b, Value* obj, Value* ptr, Value* idx32, Value* index,
                                                 Value* val, uint32_t strict, BasicBlock* bb_done,
                                                 const std::string& prefix) {
    BasicBlock* at = b.current_block();
    BasicBlock* bb_in = b.append_block(prefix + "_vin");
    BasicBlock* bb_u8_chk = b.append_block(prefix + "_u8c");
    BasicBlock* bb_u8 = b.append_block(prefix + "_u8");
    BasicBlock* bb_not_u8 = b.append_block(prefix + "_nu8");
    BasicBlock* bb_f32 = b.append_block(prefix + "_f32");
    BasicBlock* bb_not_f32 = b.append_block(prefix + "_nf32");
    BasicBlock* bb_f64 = b.append_block(prefix + "_f64");
    BasicBlock* stub = b.append_block(prefix + "_vstub");
    stub->set_cold();

    b.position_at_end(at);
    Value* vlen = with_alias_class(b.build_load(Type::i32(), ptr, BRONZE_ABI_TA_LENGTH_OFFSET),
                                   kTypedArrayHeaderAliasClass);
    Value* number = b.build_ule(val, iconst(b, kBronzeNumberMaxBits));
    b.build_br_if(b.build_and(b.build_ult(idx32, vlen), number), bb_in, stub);

    b.position_at_end(bb_in);
    Value* kind = with_alias_class(b.build_load(Type::i32(), ptr, BRONZE_ABI_TA_KIND_OFFSET),
                                   kTypedArrayHeaderAliasClass);
    Value* data = view_data(b, ptr);
    Value* idx64 = b.build_zext_i64(idx32);
    b.build_br_if(b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_UINT8)), bb_u8_chk, bb_not_u8);

    b.position_at_end(bb_u8_chk);
    {
        Value* in_range = b.build_ult(b.build_and(val, iconst(b, 0x7FFFFFFFFFFFFFFFULL)),
                                      iconst(b, 0x43E0000000000000ULL));
        b.build_br_if(in_range, bb_u8, stub);
    }

    b.position_at_end(bb_u8);
    {
        Value* iv = b.build_trunc_i32(b.build_fptosi_i64(b.build_bitcast_f64_i64(val)));
        view_element_store(b, data, idx64, BRONZE_ABI_TA_KIND_UINT8, iv);
        b.build_br(bb_done);
    }

    b.position_at_end(bb_not_u8);
    b.build_br_if(b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_FLOAT32)), bb_f32, bb_not_f32);

    b.position_at_end(bb_f32);
    {
        view_element_store(b, data, idx64, BRONZE_ABI_TA_KIND_FLOAT32, b.build_bitcast_f64_i64(val));
        b.build_br(bb_done);
    }

    b.position_at_end(bb_not_f32);
    b.build_br_if(b.build_eq(kind, b.build_iconst_i32(BRONZE_ABI_TA_KIND_FLOAT64)), bb_f64, stub);

    b.position_at_end(bb_f64);
    {
        view_element_store(b, data, idx64, BRONZE_ABI_TA_KIND_FLOAT64, b.build_bitcast_f64_i64(val));
        b.build_br(bb_done);
    }

    b.position_at_end(stub);
    b.build_call(stub_sym(kViewSetStub), Type::void_type(),
                 {obj, idx32, boxed_key(b, index), val, b.build_iconst_i32(static_cast<int32_t>(strict))});
    b.build_br(bb_done);
}

void PropertyLoweringHelper::lower_string_elem_get_fast(Builder& b, Value* obj, Value* idx32, Value* idx_ok,
                                                        BasicBlock* bb_merge, BasicBlock* bb_slow,
                                                        const std::string& prefix) {
    constexpr uint64_t kStringTagBits = uint64_t{BRONZE_ABI_TAG_STRING} << 48;
    constexpr uint64_t kPayloadLimit = uint64_t{1} << 48;
    BasicBlock* at = b.current_block();
    BasicBlock* bb_s = b.append_block(prefix + "_str");
    BasicBlock* bb_in = b.append_block(prefix + "_sin");
    BasicBlock* bb_view = b.append_block(prefix + "_sview");
    BasicBlock* bb_flat = b.append_block(prefix + "_sflat");
    BasicBlock* bb_l1 = b.append_block(prefix + "_sl1");
    BasicBlock* bb_u16 = b.append_block(prefix + "_su16");
    BasicBlock* bb_lookup = b.append_block(prefix + "_slk");
    bb_s->set_cold();
    bb_in->set_cold();
    bb_view->set_cold();
    bb_flat->set_cold();
    bb_l1->set_cold();
    bb_u16->set_cold();
    bb_lookup->set_cold();
    Value* data_str = b.add_block_param(bb_flat, Type::i64());
    Value* ch_param = b.add_block_param(bb_lookup, Type::i64());

    b.position_at_end(at);
    Value* sptr = b.build_xor(obj, iconst(b, kStringTagBits));
    Value* is_str = b.build_ult(sptr, iconst(b, kPayloadLimit));
    b.build_br_if(idx_ok ? b.build_and(is_str, idx_ok) : is_str, bb_s, bb_slow);

    b.position_at_end(bb_s);
    Value* slen = b.build_load(Type::i32(), sptr, BRONZE_ABI_STRING_LENGTH_OFFSET);
    Value* sflags = b.build_load(Type::i32(), sptr, BRONZE_ABI_STRING_FLAGS_OFFSET);
    Value* is_l1 = b.build_eq(b.build_and(sflags, b.build_iconst_i32(BRONZE_ABI_STRING_UTF16_BIT)),
                              b.build_iconst_i32(0));
    Module* mod = at->parent()->parent();
    Value* tls_ptr = (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                                         : b.build_call("bronze_tls_block_addr", Type::i64(), {});
    Value* tbl = b.build_load(Type::i64(), tls_ptr, BRONZE_TLS_LATIN1_CHAR_TABLE_OFF);
    Value* ok = b.build_and(b.build_ult(idx32, slen), b.build_ne(tbl, iconst(b, 0)));
    b.build_br_if(ok, bb_in, bb_slow);

    b.position_at_end(bb_in);
    Value* hdr0 = b.build_load(Type::i32(), sptr, 0);
    Value* is_view =
        b.build_ne(b.build_and(hdr0, b.build_iconst_i32(BRONZE_ABI_STRING_VIEW_BIT << 16)), b.build_iconst_i32(0));
    b.build_br_if(is_view, bb_view, {}, bb_flat, {sptr});

    b.position_at_end(bb_view);
    Value* buf = b.build_xor(b.build_load(Type::i64(), sptr, BRONZE_ABI_STRING_DATA_OFFSET), iconst(b, kStringTagBits));
    b.build_br(bb_flat, {buf});

    b.position_at_end(bb_flat);
    Value* idx64 = b.build_zext_i64(idx32);
    b.build_br_if(is_l1, bb_l1, bb_u16);

    b.position_at_end(bb_l1);
    Value* ch8 = b.build_zext_i64(b.build_load(Type::i8(), b.build_add(data_str, idx64),
                                               BRONZE_ABI_STRING_DATA_OFFSET));
    b.build_br(bb_lookup, {ch8});

    b.position_at_end(bb_u16);
    Value* ch16 = b.build_zext_i64(b.build_load(Type::i16(), b.build_add(data_str, b.build_shl(idx64, iconst(b, 1))),
                                                BRONZE_ABI_STRING_DATA_OFFSET));
    b.build_br_if(b.build_ult(ch16, iconst(b, 256)), bb_lookup, {ch16}, bb_slow, {});

    b.position_at_end(bb_lookup);
    Value* ch_ptr = b.build_load(Type::i64(), b.build_add(tbl, b.build_shl(ch_param, iconst(b, 3))), 0);
    b.build_br(bb_merge, {b.build_or(ch_ptr, iconst(b, kStringTagBits))});
}

}  // namespace il2mir
