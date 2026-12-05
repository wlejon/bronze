// `key in obj` (`BronzeOp::In`) lowering and its 2-way site-cell stub.
//
// Each `Op::In` with a slow site owns a 5-u64 cell in `__bronze_elem_cells`
// (elem_cells.h):
//   word 0: way-0 plain Shape* (0 = empty)
//   word 1: way-0 arena StringHeader Value bits
//   word 2: way-1 plain Shape* (0 = empty)
//   word 3: way-1 arena StringHeader Value bits
//   word 4: (proto_epoch << 2) | (way1_ans << 1) | way0_ans
//
// Plain objects with arena string keys answer inline on way-0 and via the
// shared module stub on way-1 without entering C++; dense arrays with integer
// keys answer inline from their elements block; everything else delegates to
// `bronze_has_property_cell` / `bronze_has_property`.

#include "il/il_op.h"
#include "il_abi.h"
#include "il_lowering_ops.h"
#include "il_prop_stubs.h"
#include "il_property.h"
#include <brass/mir/function.hpp>
#include <brass/mir/module.hpp>
#include <string>

namespace il2mir {

namespace {

constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr int64_t kPayloadLimit = int64_t{1} << 48;
constexpr int32_t kPlainHeaderLow = (BRONZE_ABI_OBJ_FLAGS_PLAIN << 16) | BRONZE_ABI_TAG_OBJECT;
constexpr int32_t kArrayHeaderLow = (BRONZE_ABI_OBJ_FLAGS_ARRAY << 16) | BRONZE_ABI_TAG_OBJECT;

Value* iconst(Builder& b, uint64_t v) { return b.build_iconst_i64(static_cast<int64_t>(v)); }

Value* tls_ptr(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    if (mod && mod->pinned_tls_register()) return b.build_pinned_tls_read();
    return b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

Value* tls_word(Builder& b, int32_t off) { return b.build_load(Type::i64(), tls_ptr(b), off); }

Value* boxed_key_value(Builder& b, Value* key) {
    if (key->type() == Type::i32()) return b.build_bitcast_i64_f64(b.build_sitofp_f64_i32(key));
    if (key->type() == Type::f64()) return box_f64_bits(b, key);
    return key;
}

struct HasElemIndex {
    Value* idx = nullptr;
    Value* ok = nullptr;
};

HasElemIndex has_elem_index(Builder& b, Value* key) {
    if (key->type() == Type::i32()) return {key, nullptr};
    if (key->type() == Type::f64()) {
        Value* k = b.build_fptosi_i32(key);
        return {k, b.build_eq(b.build_sitofp_f64_i32(k), key)};
    }
    Value* bits = key->type().is_tagged() ? b.build_bitcast_tagged_i64(key) : key;
    Value* f = b.build_bitcast_f64_i64(bits);
    Value* k = b.build_fptosi_i32(f);
    Value* number = b.build_ule(bits, iconst(b, kBronzeNumberMaxBits));
    return {k, b.build_and(number, b.build_eq(b.build_sitofp_f64_i32(k), f))};
}

}  // namespace

Value* PropertyLoweringHelper::lower_has_elem(Builder& b, Value* obj, Value* key) {
    BasicBlock* cur = b.current_block();
    const std::string prefix = "has_elem_" + std::to_string(cur->parent()->next_block_id());
    Value* cell = elem_cell(b);
    const bool numeric_key = key->type() == Type::i32() || key->type() == Type::f64();

    if (cell != nullptr && !numeric_key) {
        BasicBlock* bb_obj = b.append_block(prefix + "_obj");
        BasicBlock* bb_plain = b.append_block(prefix + "_plain");
        BasicBlock* bb_stub = b.append_block(prefix + "_stub");
        BasicBlock* bb_nonplain = b.append_block(prefix + "_nonplain");
        BasicBlock* bb_arr = b.append_block(prefix + "_arr");
        BasicBlock* bb_load = b.append_block(prefix + "_load");
        BasicBlock* bb_fallback = b.append_block(prefix + "_fallback");
        BasicBlock* bb_merge = b.append_block(prefix + "_merge");
        Value* result = b.add_block_param(bb_merge, Type::i32());
        bb_fallback->set_cold();

        b.position_at_end(cur);
        Value* boxed_key = boxed_key_value(b, key);
        Value* ptr = object_address(b, obj);
        b.build_br_if(is_object_address(b, ptr), bb_obj, bb_fallback);

        b.position_at_end(bb_obj);
        Value* header = b.build_load(Type::i32(), ptr, 0);
        b.build_br_if(b.build_eq(header, b.build_iconst_i32(kPlainHeaderLow)), bb_plain, bb_nonplain);

        b.position_at_end(bb_plain);
        Value* shape = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
        Value* cshape0 = b.build_load(Type::i64(), cell, 0);
        Value* ckey0 = b.build_load(Type::i64(), cell, 8);
        Value* word4 = b.build_load(Type::i64(), cell, 32);
        Value* epoch_ok = b.build_eq(b.build_lshr(word4, iconst(b, 2)), tls_word(b, BRONZE_TLS_PROTO_EPOCH_OFF));
        Value* hit0 = b.build_and(b.build_and(b.build_eq(shape, cshape0), b.build_eq(boxed_key, ckey0)), epoch_ok);
        Value* ans0 = b.build_trunc_i32(b.build_and(word4, iconst(b, 1)));
        b.build_br_if(hit0, bb_merge, {ans0}, bb_stub, {});

        b.position_at_end(bb_stub);
        Value* stub_ans = b.build_call(stub_sym(kHasPropCellStub), Type::i32(), {boxed_key, obj, cell});
        b.build_br(bb_merge, {stub_ans});

        b.position_at_end(bb_nonplain);
        const HasElemIndex ei = has_elem_index(b, key);
        Value* is_arr = b.build_eq(header, b.build_iconst_i32(kArrayHeaderLow));
        b.build_br_if(ei.ok ? b.build_and(is_arr, ei.ok) : is_arr, bb_arr, bb_fallback);

        b.position_at_end(bb_arr);
        Value* ashape = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
        Value* is_bare = b.build_eq(ashape, tls_word(b, BRONZE_TLS_ARRAY_SHAPE_OFF));
        Value* mask = b.build_select(is_bare, tls_word(b, BRONZE_TLS_BARE_ARRAY_ELEMS_TAG_MASK_OFF),
                                     tls_word(b, BRONZE_TLS_ARRAY_ELEMS_TAG_MASK_OFF));
        Value* elems = array_header_load(b, Type::i64(), ptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
        Value* has_elems = b.build_eq(b.build_and(elems, mask), iconst(b, kObjectTagBits));
        Value* len = array_header_load(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET);
        b.build_br_if(b.build_and(has_elems, b.build_ult(ei.idx, len)), bb_load, bb_fallback);

        b.position_at_end(bb_load);
        Value* elem = array_element_load(b, array_elements(b, ptr), b.build_zext_i64(ei.idx));
        b.build_br_if(b.build_eq(elem, iconst(b, BRONZE_ABI_HOLE_BITS)), bb_fallback, {}, bb_merge,
                      {b.build_iconst_i32(1)});

        b.position_at_end(bb_fallback);
        Value* answer = b.build_call("bronze_has_property", Type::i32(), {boxed_key, obj});
        b.build_br(bb_merge, {b.build_and(answer, b.build_iconst_i32(1))});

        b.position_at_end(bb_merge);
        return result;
    }

    const HasElemIndex ei = has_elem_index(b, key);
    BasicBlock* bb_obj = b.append_block(prefix + "_obj");
    BasicBlock* bb_arr = b.append_block(prefix + "_arr");
    BasicBlock* bb_load = b.append_block(prefix + "_load");
    BasicBlock* bb_slow = b.append_block(prefix + "_slow");
    BasicBlock* bb_merge = b.append_block(prefix + "_merge");
    Value* result = b.add_block_param(bb_merge, Type::i32());

    b.position_at_end(cur);
    Value* ptr = object_address(b, obj);
    Value* is_obj = is_object_address(b, ptr);
    b.build_br_if(ei.ok ? b.build_and(is_obj, ei.ok) : is_obj, bb_obj, bb_slow);

    b.position_at_end(bb_obj);
    Value* header = b.build_load(Type::i32(), ptr, 0);
    b.build_br_if(b.build_eq(header, b.build_iconst_i32(kArrayHeaderLow)), bb_arr, bb_slow);

    b.position_at_end(bb_arr);
    Value* shape = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    Value* is_bare = b.build_eq(shape, tls_word(b, BRONZE_TLS_ARRAY_SHAPE_OFF));
    Value* mask = b.build_select(is_bare, tls_word(b, BRONZE_TLS_BARE_ARRAY_ELEMS_TAG_MASK_OFF),
                                 tls_word(b, BRONZE_TLS_ARRAY_ELEMS_TAG_MASK_OFF));
    Value* elems = array_header_load(b, Type::i64(), ptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET);
    Value* has_elems = b.build_eq(b.build_and(elems, mask), iconst(b, kObjectTagBits));
    Value* len = array_header_load(b, Type::i32(), ptr, BRONZE_ABI_ARRAY_LENGTH_OFFSET);
    b.build_br_if(b.build_and(has_elems, b.build_ult(ei.idx, len)), bb_load, bb_slow);

    b.position_at_end(bb_load);
    Value* elem = array_element_load(b, array_elements(b, ptr), b.build_zext_i64(ei.idx));
    b.build_br_if(b.build_eq(elem, iconst(b, BRONZE_ABI_HOLE_BITS)), bb_slow, {}, bb_merge, {b.build_iconst_i32(1)});

    b.position_at_end(bb_slow);
    Value* answer = b.build_call("bronze_has_property", Type::i32(), {boxed_key_value(b, key), obj});
    b.build_br(bb_merge, {b.build_and(answer, b.build_iconst_i32(1))});

    b.position_at_end(bb_merge);
    return result;
}

void build_has_prop_stub(Function* fn) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* key = b.add_block_param(entry, Type::i64());
    Value* obj = b.add_block_param(entry, Type::i64());
    Value* cell = b.add_block_param(entry, Type::i64());
    BasicBlock* bb_obj = b.append_block("hp_obj");
    BasicBlock* bb_plain = b.append_block("hp_plain");
    BasicBlock* bb_hit1 = b.append_block("hp_hit1");
    BasicBlock* bb_helper = b.append_block("hp_helper");
    bb_helper->set_cold();

    b.position_at_end(entry);
    Value* ptr = b.build_xor(obj, iconst(b, kObjectTagBits));
    b.build_br_if(b.build_ult(ptr, iconst(b, static_cast<uint64_t>(kPayloadLimit))), bb_obj, bb_helper);

    b.position_at_end(bb_obj);
    Value* header = b.build_load(Type::i32(), ptr, 0);
    b.build_br_if(b.build_eq(header, b.build_iconst_i32(kPlainHeaderLow)), bb_plain, bb_helper);

    b.position_at_end(bb_plain);
    Value* shape = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    Value* cshape1 = b.build_load(Type::i64(), cell, 16);
    Value* ckey1 = b.build_load(Type::i64(), cell, 24);
    Value* word4 = b.build_load(Type::i64(), cell, 32);
    Value* epoch_ok = b.build_eq(b.build_lshr(word4, iconst(b, 2)), tls_word(b, BRONZE_TLS_PROTO_EPOCH_OFF));
    Value* hit1 = b.build_and(b.build_and(b.build_eq(shape, cshape1), b.build_eq(key, ckey1)), epoch_ok);
    b.build_br_if(hit1, bb_hit1, bb_helper);

    b.position_at_end(bb_hit1);
    b.build_ret(b.build_trunc_i32(b.build_and(b.build_lshr(word4, iconst(b, 1)), iconst(b, 1))));

    b.position_at_end(bb_helper);
    Value* ans = b.build_call("bronze_has_property_cell", Type::i32(), {key, obj, cell});
    b.build_ret(b.build_and(ans, b.build_iconst_i32(1)));
    fn->rebuild_cfg_predecessors();
}

Value* PropertyLoweringHelper::lower_instanceof(Builder& b, Value* obj, Value* ctor) {
    Value* cell = elem_cell(b);
    if (cell == nullptr) {
        Value* ans = b.build_call("bronze_instanceof", Type::i32(), {obj, ctor});
        return b.build_and(ans, b.build_iconst_i32(1));
    }
    if (cold_code()) {
        return b.build_call(stub_sym(kInstanceofStub), Type::i32(), {obj, ctor, cell});
    }

    BasicBlock* cur = b.current_block();
    const std::string prefix = "io_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* bb_cert = b.append_block(prefix + "_cert");
    BasicBlock* bb_obj = b.append_block(prefix + "_obj");
    BasicBlock* bb_mega = b.append_block(prefix + "_mega");
    BasicBlock* bb_mega_probe = b.append_block(prefix + "_megap");
    BasicBlock* bb_mega_t = b.append_block(prefix + "_mega_t");
    BasicBlock* bb_stub = b.append_block(prefix + "_stub");
    BasicBlock* bb_done = b.append_block(prefix + "_done");
    Value* res = b.add_block_param(bb_done, Type::i32());
    bb_stub->set_cold();

    b.position_at_end(cur);
    Value* cell_ctor = b.build_load(Type::i64(), cell, BRONZE_ABI_INSTANCEOF_CELL_CTOR * 8);
    b.build_br_if(b.build_eq(ctor, cell_ctor), bb_cert, bb_stub);

    b.position_at_end(bb_cert);
    Value* ptr = object_address(b, obj);
    b.build_br_if(is_object_address(b, ptr), bb_obj, {}, bb_done, {b.build_iconst_i32(0)});

    b.position_at_end(bb_obj);
    Value* shape0 = with_alias_class(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET), kShapeWordAliasClass);
    Value* memo_ans = b.build_trunc_i32(b.build_load(Type::i64(), cell, BRONZE_ABI_INSTANCEOF_CELL_ANSWER * 8));
    Value* memo_shape = b.build_load(Type::i64(), cell, BRONZE_ABI_INSTANCEOF_CELL_SHAPE * 8);
    b.build_br_if(b.build_eq(shape0, memo_shape), bb_done, {memo_ans}, bb_mega, {});

    b.position_at_end(bb_mega);
    Value* inst_shape = b.build_load(Type::i64(), cell, BRONZE_ABI_INSTANCEOF_CELL_INSTANCE * 8);
    b.build_br_if(b.build_ne(inst_shape, iconst(b, 0)), bb_mega_probe, bb_stub);

    b.position_at_end(bb_mega_probe);
    Value* h32 = b.build_trunc_i32(b.build_lshr(b.build_xor(shape0, inst_shape), iconst(b, 4)));
    Value* h_raw = b.build_mul(h32, b.build_iconst_i32(static_cast<int32_t>(0x9e3779b1u)));
    Value* mega_idx = b.build_zext_i64(b.build_lshr(h_raw, b.build_iconst_i32(32 - BRONZE_ABI_MEGA_INSTANCEOF_BITS)));
    Value* mega_at = b.build_add(tls_ptr(b), b.build_add(b.build_shl(mega_idx, iconst(b, 4)),
                                                         iconst(b, BRONZE_TLS_MEGA_INSTANCEOF_OFF)));
    b.build_br_if(b.build_eq(b.build_load(Type::i64(), mega_at, 0), shape0), bb_mega_t, bb_stub);

    b.position_at_end(bb_mega_t);
    Value* w1 = b.build_load(Type::i64(), mega_at, 8);
    Value* diff = b.build_xor(w1, inst_shape);
    b.build_br_if(b.build_ule(diff, iconst(b, 1)), bb_done, {b.build_trunc_i32(diff)}, bb_stub, {});

    b.position_at_end(bb_stub);
    b.build_br(bb_done, {b.build_call(stub_sym(kInstanceofStub), Type::i32(), {obj, ctor, cell})});

    b.position_at_end(bb_done);
    return res;
}

}  // namespace il2mir
