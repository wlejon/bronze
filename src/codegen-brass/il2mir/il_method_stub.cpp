// The method-call stub (il_prop_stubs.h): what a method site's inline way-0 arm
// misses to (il_call_entry.cpp, lower_method_call_inline). A plain receiver of
//   way 1's shape: its DIRECT entry (the same test as way 0's) or its SLOT
//     entry's callee;
//   no way's shape, at a full site (way 1 filled): the thread's
//     megamorphic table, which the helper's miss filled with the method's
//     read (rt_method_call.cpp): an own slot, or a data slot 1..kMaxWalk
//     links up while the epoch holds. Every BRONZE_ABI_METHOD_IC_MEGA_RELATCH-th
//     answer goes to the helper instead, whose latch moves the receiver into
//     way 0 (the count in word 11 is never reset; bronze_abi_layout.h).
// Exotic receivers (Arrays, TypedArrays, RegExps, DataViews, Functions) also
// execute their EXOTIC DIRECT entries here, and function receivers with cached
// own statics execute via the STATICS SLOT form.
// Everything else is bronze_call_method with the same operands.
#include "il_prop_stubs.h"

#include "il_abi.h"
#include "il_call_entry.h"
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
constexpr int64_t kMaxWalk = 8;

Value* imm(Builder& b, int64_t v) { return b.build_iconst_i64(v); }

Value* tls(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    return (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                               : b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

Value* way_word(Builder& b, Value* site, int way, int32_t field) {
    return b.build_load(Type::i64(), site, way * static_cast<int32_t>(BRONZE_ABI_IC_ENTRY_SIZE) + field);
}

void mega_probe(Builder& b, Value* site, int last_way, Value* shape, Value* key, BasicBlock* hit, BasicBlock* miss) {
    BasicBlock* cur = b.current_block();
    BasicBlock* probe = b.append_block(std::string(cur->name()) + "_mega");
    b.position_at_end(cur);
    b.build_br_if(b.build_ne(way_word(b, site, last_way, BRONZE_ABI_IC_SHAPE_OFFSET), imm(b, 0)), probe, miss);
    b.position_at_end(probe);
    emit_mega_prop_probe(b, shape, key, hit, miss);
}

}  // namespace

void build_method_call_stub(Function* fn, bool cache_evidence) {
    Builder b(*fn->parent());
    b.set_function(fn);
    BasicBlock* entry = b.append_block("entry");
    Value* recv = b.add_block_param(entry, Type::i64());
    Value* key = b.add_block_param(entry, Type::i32());
    Value* argc = b.add_block_param(entry, Type::i32());
    Value* argv = b.add_block_param(entry, Type::ptr());
    Value* site = b.add_block_param(entry, Type::ptr());
    BasicBlock* object = b.append_block("mc_object");
    BasicBlock* plain = b.append_block("mc_plain");
    BasicBlock* way1 = b.append_block("mc_way1");
    BasicBlock* direct = b.append_block("mc_direct");
    BasicBlock* way1_slot = b.append_block("mc_way1_slot");
    BasicBlock* gate = b.append_block("mc_mega_gate");
    BasicBlock* call = b.append_block("mc_call");
    Value* callee = b.add_block_param(call, Type::i64());
    BasicBlock* helper = b.append_block("mc_helper");
    helper->set_cold();
    auto word_at = [&](int32_t w) { return b.build_load(Type::i64(), site, w * 8); };

    BasicBlock* prim = b.append_block("mc_prim");
    BasicBlock* exotic = b.append_block("mc_exotic");
    b.position_at_end(entry);
    // Way 0's EXOTIC and PRIMITIVE forms (bronze_abi_layout.h, the method
    // site contract): word 0 odd, its kind field the receiver's heap kind or
    // value tag. Loaded only in prim / exotic so the plain path never spills w0.
    auto read_w0_kind_exotic = [&](Value*& out_kind, Value*& out_exotic) {
        Value* w0 = word_at(0);
        out_kind = b.build_and(b.build_lshr(w0, imm(b, BRONZE_ABI_METHOD_IC_KIND_SHIFT)),
                               imm(b, 0xFFFFFFFFLL >> BRONZE_ABI_METHOD_IC_KIND_SHIFT));
        out_exotic = b.build_ne(b.build_and(w0, imm(b, static_cast<int64_t>(BRONZE_ABI_METHOD_IC_EXOTIC_BIT))),
                                imm(b, 0));
        return w0;
    };
    Value* ptr = b.build_xor(recv, imm(b, static_cast<int64_t>(kObjectTagBits)));
    b.build_br_if(b.build_ult(ptr, imm(b, kPayloadLimit)), object, prim);
    b.position_at_end(object);
    b.build_br_if(b.build_eq(b.build_load(Type::i32(), ptr, 0), b.build_iconst_i32(kPlainHeaderLow)), plain, exotic);

    // A string or number receiver: the SLOT form against the intrinsic in
    // the env word, whose shape the aux word pins; the slot's current
    // function is called (the `call` block's entry test).
    b.position_at_end(prim);
    {
        BasicBlock* holder_ok = b.append_block("mc_prim_holder");
        BasicBlock* holder_plain = b.append_block("mc_prim_plain");
        BasicBlock* read = b.append_block("mc_prim_read");
        b.position_at_end(prim);
        Value* w0_kind = nullptr;
        Value* w0_exotic = nullptr;
        read_w0_kind_exotic(w0_kind, w0_exotic);
        Value* is_number = b.build_ule(recv, imm(b, static_cast<int64_t>(kBronzeNumberMaxBits)));
        Value* kind = b.build_select(is_number, imm(b, BRONZE_ABI_METHOD_IC_KIND_NUMBER), b.build_lshr(recv, imm(b, 48)));
        Value* slot_plus_one = b.build_lshr(word_at(BRONZE_ABI_METHOD_IC_ARITY_WORD), imm(b, BRONZE_ABI_METHOD_IC_SLOT_SHIFT));
        Value* ok = b.build_and(b.build_and(w0_exotic, b.build_eq(w0_kind, kind)), b.build_ne(slot_plus_one, imm(b, 0)));
        b.build_br_if(ok, holder_ok, helper);
        b.position_at_end(holder_ok);
        Value* hptr = b.build_xor(word_at(BRONZE_ABI_METHOD_IC_ENV_WORD), imm(b, static_cast<int64_t>(kObjectTagBits)));
        b.build_br_if(b.build_ult(hptr, imm(b, kPayloadLimit)), holder_plain, helper);
        b.position_at_end(holder_plain);
        Value* plain_holder = b.build_eq(b.build_load(Type::i32(), hptr, 0), b.build_iconst_i32(kPlainHeaderLow));
        Value* same_shape = b.build_eq(b.build_load(Type::i64(), hptr, BRONZE_ABI_OBJ_SHAPE_OFFSET),
                                       word_at(BRONZE_ABI_METHOD_IC_AUX_WORD));
        b.build_br_if(b.build_and(plain_holder, same_shape), read, helper);
        b.position_at_end(read);
        b.build_br(call, {PropertyLoweringHelper::load_slot_at(b, hptr, b.build_sub(slot_plus_one, imm(b, 1)))});
    }

    // An Array, TypedArray, RegExp, DataView or Function: either an EXOTIC
    // DIRECT entry (w0_exotic set: kind guard, aux word at carried offset,
    // epoch for every kind except Array, and DIRECT entry if argc >= arity), or
    // a Function receiver's STATICS SLOT entry (w0_exotic clear, w0 == shape).
    b.position_at_end(exotic);
    {
        BasicBlock* exotic_match = b.append_block("mc_exotic_match");
        BasicBlock* aux_test = b.append_block("mc_exotic_aux");
        BasicBlock* epoch_test = b.append_block("mc_exotic_epoch");
        BasicBlock* enter = b.append_block("mc_exotic_enter");
        BasicBlock* fn_statics = b.append_block("mc_fn_statics");
        BasicBlock* fn_statics_read = b.append_block("mc_fn_statics_read");
        b.position_at_end(exotic);
        Value* w0_kind = nullptr;
        Value* w0_exotic = nullptr;
        Value* w0 = read_w0_kind_exotic(w0_kind, w0_exotic);
        static_assert(BRONZE_ABI_OBJ_FLAGS_OFFSET == 2, "the flags are the header word's bits 16..31");
        Value* flags = b.build_lshr(b.build_zext_i64(b.build_load(Type::i32(), ptr, 0)), imm(b, 16));
        b.build_br_if(w0_exotic, exotic_match, fn_statics);

        b.position_at_end(exotic_match);
        b.build_br_if(b.build_eq(w0_kind, flags), aux_test, helper);
        b.position_at_end(aux_test);
        Value* aux = b.build_load(Type::i64(), b.build_add(ptr, b.build_lshr(w0, imm(b, BRONZE_ABI_METHOD_IC_BOX_SHIFT))), 0);
        Value* arity_word = word_at(BRONZE_ABI_METHOD_IC_ARITY_WORD);
        Value* entry_ok = b.build_ule(b.build_xor(arity_word, imm(b, static_cast<int64_t>(BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT))),
                                      b.build_zext_i64(argc));
        b.build_br_if(b.build_and(b.build_eq(aux, word_at(BRONZE_ABI_METHOD_IC_AUX_WORD)), entry_ok), epoch_test, helper);
        BasicBlock* fn_parent_check = b.append_block("mc_exotic_fn_parent");
        BasicBlock* fn_parent_load = b.append_block("mc_exotic_fn_parent_load");
        b.position_at_end(epoch_test);
        Value* epoch_ok = b.build_eq(word_at(BRONZE_ABI_METHOD_IC_EPOCH_WORD),
                                     b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
        Value* array = b.build_eq(flags, imm(b, BRONZE_ABI_OBJ_FLAGS_ARRAY));
        b.build_br_if(b.build_or(array, epoch_ok), fn_parent_check, helper);
        b.position_at_end(fn_parent_check);
        constexpr uint64_t kFnShapeLatch =
            (uint64_t{BRONZE_ABI_OBJ_SHAPE_OFFSET} << BRONZE_ABI_METHOD_IC_BOX_SHIFT) |
            (uint64_t{BRONZE_ABI_OBJ_FLAGS_FUNCTION} << BRONZE_ABI_METHOD_IC_KIND_SHIFT) |
            BRONZE_ABI_METHOD_IC_EXOTIC_BIT;
        b.build_br_if(b.build_eq(w0, imm(b, static_cast<int64_t>(kFnShapeLatch))), fn_parent_load, enter);
        b.position_at_end(fn_parent_load);
        Value* parent_ok = b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_PARENT_OFFSET),
                                      imm(b, static_cast<int64_t>(BRONZE_ABI_UNDEFINED_BITS)));
        b.build_br_if(parent_ok, enter, helper);
        b.position_at_end(enter);
        b.build_ret(b.build_call_indirect(b.build_load(Type::ptr(), site, BRONZE_ABI_METHOD_IC_CODE_WORD * 8), Type::i64(),
                                          {word_at(BRONZE_ABI_METHOD_IC_ENV_WORD), recv, argc, argv}));

        b.position_at_end(fn_statics);
        Value* is_fn = b.build_eq(flags, imm(b, BRONZE_ABI_OBJ_FLAGS_FUNCTION));
        Value* same_shape = b.build_and(b.build_ne(w0, imm(b, 0)),
                                        b.build_eq(b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET), w0));
        Value* slot_plus_one = b.build_lshr(word_at(BRONZE_ABI_METHOD_IC_ARITY_WORD), imm(b, BRONZE_ABI_METHOD_IC_SLOT_SHIFT));
        Value* has_slot = b.build_ne(slot_plus_one, imm(b, 0));
        b.build_br_if(b.build_and(b.build_and(is_fn, same_shape), has_slot), fn_statics_read, helper);
        b.position_at_end(fn_statics_read);
        Value* slot_word = b.build_sub(slot_plus_one, imm(b, 1));
        b.build_br(call, {PropertyLoweringHelper::load_slot_at(b, ptr, slot_word)});
    }

    b.position_at_end(plain);
    Value* shape = b.build_load(Type::i64(), ptr, BRONZE_ABI_OBJ_SHAPE_OFFSET);
    b.build_br_if(b.build_eq(shape, word_at(BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD)), way1, gate);

    b.position_at_end(way1);
    Value* arity1 = word_at(BRONZE_ABI_METHOD_IC_WAY1_ARITY_WORD);
    Value* entry_ok = b.build_ule(b.build_xor(arity1, imm(b, static_cast<int64_t>(BRONZE_ABI_METHOD_IC_DIRECT_ENTRY_BIT))),
                                  b.build_zext_i64(argc));
    Value* epoch_ok = b.build_eq(word_at(BRONZE_ABI_METHOD_IC_WAY1_EPOCH_WORD),
                                 b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
    b.build_br_if(b.build_and(entry_ok, epoch_ok), direct, way1_slot);
    b.position_at_end(direct);
    b.build_ret(b.build_call_indirect(
        b.build_load(Type::ptr(), site, BRONZE_ABI_METHOD_IC_WAY1_CODE_WORD * 8), Type::i64(),
        {word_at(BRONZE_ABI_METHOD_IC_WAY1_ENV_WORD), recv, argc, argv}));
    b.position_at_end(way1_slot);
    {
        BasicBlock* slot_read = b.append_block("mc_way1_read");
        b.position_at_end(way1_slot);
        b.build_br_if(b.build_uge(arity1, imm(b, int64_t{1} << BRONZE_ABI_METHOD_IC_SLOT_SHIFT)), slot_read, helper);
        b.position_at_end(slot_read);
        Value* slot_word = b.build_sub(b.build_lshr(arity1, imm(b, BRONZE_ABI_METHOD_IC_SLOT_SHIFT)), imm(b, 1));
        b.build_br(call, {PropertyLoweringHelper::load_slot_at(b, ptr, slot_word)});
    }

    // A full site: way 1 holds a shape (a latch fills way 0 and moves the
    // resident to way 1). During a harvest build (`cache_evidence`), bypass
    // the megamorphic table so every distinct off-way receiver reaches
    // `bronze_call_method` -> `rtIcHarvestNoteMethodLatch`.
    b.position_at_end(gate);
    if (cache_evidence) {
        b.build_br(helper);
    } else {
        BasicBlock* hit = b.append_block("mc_mega_hit");
        Value* word = b.add_block_param(hit, Type::i64());
        Value* epoch = b.add_block_param(hit, Type::i64());
        BasicBlock* chain = b.append_block("mc_chain");
        BasicBlock* holder_bb = b.append_block("mc_holder");
        Value* holder = b.add_block_param(holder_bb, Type::i64());
        BasicBlock* counted = b.append_block("mc_counted");
        Value* counted_fn = b.add_block_param(counted, Type::i64());

        b.position_at_end(gate);
        static_assert(BRONZE_ABI_METHOD_IC_WAY1_SHAPE_WORD * 8 == 2 * BRONZE_ABI_IC_ENTRY_SIZE,
                      "way 1's shape word is where a property site's way 2 shape is");
        mega_probe(b, site, 2, shape, b.build_zext_i64(key), hit, helper);

        b.position_at_end(hit);
        {
            BasicBlock* own = b.append_block("mc_own");
            b.position_at_end(hit);
            Value* depth = b.build_lshr(word, imm(b, 32));
            b.build_br_if(b.build_eq(depth, imm(b, 0)), own, chain);
            b.position_at_end(own);
            b.build_br(counted, {PropertyLoweringHelper::load_slot_at(b, ptr, word)});
            b.position_at_end(chain);
            BasicBlock* walk = b.append_block("mc_walk");
            b.position_at_end(chain);
            Value* walkable = b.build_ult(b.build_sub(depth, imm(b, 1)), imm(b, kMaxWalk));
            Value* current = b.build_eq(epoch, b.build_load(Type::i64(), tls(b), BRONZE_TLS_PROTO_EPOCH_OFF));
            b.build_br_if(b.build_and(walkable, current), walk, helper);
            b.position_at_end(walk);
            emit_walk_to_holder(b, shape, depth, holder_bb);
        }
        b.position_at_end(holder_bb);
        b.build_br(counted, {PropertyLoweringHelper::load_slot_at(b, holder, b.build_and(word, imm(b, 0xFFFFFFFFLL)))});

        b.position_at_end(counted);
        {
            constexpr int32_t kCountOff = BRONZE_ABI_METHOD_IC_MEGA_COUNT_WORD * 8;
            constexpr int64_t kRelatchMask = 4096 - 1;
            Value* count = b.build_add(b.build_load(Type::i64(), site, kCountOff), imm(b, 1));
            b.build_store(Type::i64(), site, kCountOff, count);
            Value* relatch = b.build_eq(b.build_and(count, imm(b, kRelatchMask)), imm(b, 0));
            b.build_br_if(relatch, helper, {}, call, {counted_fn});
        }
    }

    b.position_at_end(call);
    Value* fnp = direct_callee(b, callee, argc, helper);
    b.build_ret(call_function_code(b, fnp, recv, argc, argv));

    b.position_at_end(helper);
    b.build_ret(b.build_call("bronze_call_method", Type::i64(), {recv, key, argc, argv, site}));
    fn->rebuild_cfg_predecessors();
}

}  // namespace il2mir
