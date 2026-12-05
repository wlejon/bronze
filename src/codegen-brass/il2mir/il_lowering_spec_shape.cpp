#include "il_lowering.h"
#include "il_abi.h"

#include "abi/bronze_abi_layout.h"
#include <brass/mir/module.hpp>

namespace il2mir {

namespace {

inline Value* iconst64(Builder& b, uint64_t v) {
    return b.build_iconst_i64(static_cast<int64_t>(v));
}

inline Value* with_alias_class(Value* v, uint32_t cls) {
    if (v) {
        if (auto* inst = v->defining_instruction()) inst->set_alias_class(static_cast<uint8_t>(cls));
    }
    return v;
}

} // namespace

Value* IlLowering::load_shape_slot_keys_table(Builder& b, Value* shape, const char* tag) {
    BasicBlock* cur = b.current_block();
    if (auto bit = shape_slot_keys_cache_.find(cur); bit != shape_slot_keys_cache_.end()) {
        if (auto sit = bit->second.find(shape); sit != bit->second.end()) {
            return sit->second;
        }
    }
    const std::string prefix = std::string(tag) + "_" + std::to_string(cur->parent()->next_block_id());
    BasicBlock* build = b.append_block(prefix + "_build");
    build->set_cold();
    BasicBlock* have = b.append_block(prefix + "_have");
    Value* table = b.add_block_param(have, Type::i64());
    b.position_at_end(cur);
    // Keep alias_class == 0 on mutable lazy-init pointer [shape + 96] so
    // `bronze_shape_slot_keys` (SymbolRole::MetadataOnly) clobbers only it
    // and never clobbers classified JS heap loads (`alias_class != 0`).
    Value* word = b.build_load(Type::i64(), shape, BRONZE_ABI_SHAPE_SLOTKEYS_OFFSET);
    b.build_br_if(b.build_eq(word, iconst64(b, 0)), build, {}, have, {word});
    b.position_at_end(build);
    b.build_br(have, {b.build_call("bronze_shape_slot_keys", Type::i64(), {shape})});
    b.position_at_end(have);
    shape_slot_keys_cache_[have][shape] = table;
    return table;
}

bool IlLowering::lower_shape_has_own(const BronzeInstruction& inst, Builder& b, Value* shape, Value*& res_val) {
    const int64_t slot = inst.imm_i64 >> kHasOwnSlotShift;
    const bool write = (inst.imm_i64 & kHasOwnWrite) != 0;
    const bool number = (inst.imm_i64 & kHasOwnNumber) != 0;
    Value* table = load_shape_slot_keys_table(b, shape, "hasown");
    Value* entry = nullptr;
    if (slot >= 0 && static_cast<uint64_t>(slot) < BRONZE_ABI_SLOTKEY_MIN_SLOTS) {
        entry = with_alias_class(
            b.build_load(Type::i64(), table, static_cast<int32_t>(8 + 8 * static_cast<uint64_t>(slot))),
            kRuntimeWordAliasClass);
        if (auto* li = entry->defining_instruction()) li->set_non_trapping_load(true);
    } else {
        Value* count = with_alias_class(b.build_load(Type::i64(), table, 0), kRuntimeWordAliasClass);
        Value* in = b.build_ult(iconst64(b, static_cast<uint64_t>(slot)), count);
        Value* at = b.build_select(in, b.build_add(table, iconst64(b, 8 + 8 * static_cast<uint64_t>(slot))), table);
        entry = b.build_select(
            in, with_alias_class(b.build_load(Type::i64(), at, 0), kRuntimeWordAliasClass), iconst64(b, 0));
    }
    const uint64_t need_bits = BRONZE_ABI_SLOTKEY_DATA | (write ? BRONZE_ABI_SLOTKEY_WRITABLE : 0u) |
                               (number && !write ? BRONZE_ABI_SLOTKEY_NUMBER : 0u);
    const uint64_t ignored = (write ? 0u : BRONZE_ABI_SLOTKEY_WRITABLE) |
                             (number == write ? BRONZE_ABI_SLOTKEY_NUMBER : 0u);
    const uint64_t mask = ~uint64_t{ignored};
    Value* key = b.build_zext_i64(get_key_id(b, inst.index));
    Value* want = b.build_add(b.build_shl(key, iconst64(b, BRONZE_ABI_SLOTKEY_KEY_SHIFT)),
                              iconst64(b, need_bits));
    Value* match = b.build_eq(ignored == 0 ? entry : b.build_and(entry, iconst64(b, mask)), want);
    if (write) {
        Value* proto = with_alias_class(
            b.build_load(Type::i8(), shape, BRONZE_ABI_SHAPE_USEDPROTO_OFFSET), kRuntimeWordAliasClass);
        match = b.build_and(match, b.build_eq(b.build_zext_i64(proto), iconst64(b, 0)));
    }
    res_val = match;
    return true;
}

bool IlLowering::lower_shape_lacks(const BronzeInstruction& inst, Builder& b, Value* obj, Value* shape,
                                   Value*& res_val) {
    Value* table = load_shape_slot_keys_table(b, shape, "lacks");
    BasicBlock* have = b.current_block();
    const std::string prefix = "lacks_" + std::to_string(have->parent()->next_block_id());
    BasicBlock* home_found = b.append_block(prefix + "_home_found");
    BasicBlock* alt = b.append_block(prefix + "_alt");
    BasicBlock* alt_found = b.append_block(prefix + "_alt_found");
    BasicBlock* miss = b.append_block(prefix + "_miss");
    miss->set_cold();
    BasicBlock* done = b.append_block(prefix + "_done");
    Value* answer = b.add_block_param(done, Type::i32());

    b.position_at_end(have);
    Value* key = get_key_id(b, inst.index);
    Value* key64 = b.build_zext_i64(key);
    Value* lacks = b.build_sub(table, iconst64(b, BRONZE_ABI_SLOTKEY_LACKS_BYTES));
    Module* mod = b.current_block()->parent()->parent();
    Value* tls = (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                                     : b.build_call("bronze_tls_block_addr", Type::i64(), {});
    Value* epoch = b.build_load(Type::i64(), tls, BRONZE_TLS_PROTO_EPOCH_OFF);
    Value* tag = b.build_add(key64, iconst64(b, 1));
    Value* found_tag = b.build_or(tag, iconst64(b, BRONZE_ABI_SLOTKEY_LACKS_FOUND));
    auto probe = [&](Value* bucket, BasicBlock* found, BasicBlock* next) {
        Value* entry = b.build_add(lacks, b.build_shl(bucket, iconst64(b, 4)));
        Value* word0 = b.build_load(Type::i64(), entry, 0);
        Value* current = b.build_eq(b.build_load(Type::i64(), entry, 8), epoch);
        b.build_br_if(b.build_and(b.build_eq(word0, tag), current), done, {b.build_iconst_i32(1)}, found, {});
        b.position_at_end(found);
        b.build_br_if(b.build_and(b.build_eq(word0, found_tag), current), done, {b.build_iconst_i32(0)}, next, {});
    };
    const int64_t bucket_mask = BRONZE_ABI_SLOTKEY_LACKS_ENTRIES - 1;
    probe(b.build_and(key64, iconst64(b, bucket_mask)), home_found, alt);
    b.position_at_end(alt);
    Value* hash = b.build_lshr(b.build_mul(key64, iconst64(b, BRONZE_ABI_SLOTKEY_LACKS_HASH)),
                               iconst64(b, BRONZE_ABI_SLOTKEY_LACKS_HASH_SHIFT));
    probe(b.build_and(hash, iconst64(b, bucket_mask)), alt_found, miss);
    b.position_at_end(miss);
    Value* asked = b.build_call("bronze_shape_lacks", Type::i64(), {obj, key});
    b.build_br(done, {b.build_ne(asked, iconst64(b, 0))});
    b.position_at_end(done);
    res_val = answer;
    return true;
}

} // namespace il2mir
