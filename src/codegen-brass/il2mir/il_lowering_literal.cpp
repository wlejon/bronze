// Literals and construction (il_op.h): `object.literal`, `array.literal`, and
// the speculated function's forms of `new` — `fn.constructs`,
// `fn.instance_shape`, `create.this` — and of a property add, `shape.store`.
//
// An object literal is made with its final shape: the runtime remembers it
// per literal and per thread (`__bronze_literal_shapes`, il_abi.h
// kLiteralShapesSymbol) once one generic build showed it is a plain shape of
// boxed data slots 0..n-1, all inline. The fast path bump-allocates an object
// of that shape and stores the values; it is taken while the TLS block's
// empty root of the literal's size is the root the shape was found from,
// which names the current realm's Object.prototype. Any other time the
// runtime builds the object the generic way (bronze_object_literal).
//
// An array literal is a fresh array of its length (the same allocation
// `create.array` makes, whose elements block holds at least that many) with
// its elements stored in place.

#include <algorithm>

#include <brass/mir/module.hpp>

#include "il_abi.h"
#include "il_lowering.h"
#include "il_lowering_calls.h"
#include "il_lowering_ops.h"

namespace il2mir {

namespace {

constexpr uint64_t kPayloadMask = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t kObjectTagBits = uint64_t{BRONZE_ABI_TAG_OBJECT} << 48;
constexpr uint64_t kRealmMask = ~uint64_t{0} << BRONZE_ABI_FN_REALM_SHIFT;
constexpr int kVetShift = (BRONZE_ABI_FN_CTOR_VETTED_OFFSET - BRONZE_ABI_FN_FLAGS_WORD_OFFSET) * 8;

// The longest object literal that is shared: its body stores the values with
// no loop, as nothing knows of the object yet where a loop's poll may collect.
constexpr uint32_t kSharedLiteralMax = 16;

Value* tls_block(Builder& b) {
    Module* mod = b.current_block()->parent()->parent();
    return (mod && mod->pinned_tls_register()) ? b.build_pinned_tls_read()
                                               : b.build_call("bronze_tls_block_addr", Type::i64(), {});
}

}  // namespace

bool IlLowering::has_pretenure_site(uint32_t site) const {
    const std::vector<uint32_t>& sites = options_.pretenure_sites;
    return site != BronzeInstruction::kNoSlowSite && std::binary_search(sites.begin(), sites.end(), site);
}

bool IlLowering::is_number_slot_key(uint32_t key) const {
    const std::vector<uint32_t>& keys = options_.number_slot_keys;
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

Value* IlLowering::shared_object_literal(Builder& b, const BronzeInstruction& inst, uint32_t inline_slots,
                                         const std::vector<Value*>& values) {
    const std::vector<uint32_t>& keys = options_.object_literals[inst.imm_i64].keys;
    const size_t n = values.size();
    if (!can_share_op(SharedOp::ObjectLiteral) || !use_shared_ops() ||
        (options_.cache_evidence && !prop_lowering_.evidence_marked()) || prop_lowering_.cold_code() || n == 0 ||
        n > kSharedLiteralMax || has_pretenure_site(inst.slow_site)) {
        return nullptr;
    }
    uint64_t numbers = 0;
    std::vector<Value*> staged = values;
    for (size_t i = 0; i < n; ++i) {
        if (is_number_slot_key(keys[i])) numbers |= uint64_t{1} << i;
        const uint64_t pair = keys[i] | (i + 1 < n ? uint64_t{keys[i + 1]} << 32 : 0);
        if (i % 2 == 0) staged.push_back(b.build_iconst_i64(static_cast<int64_t>(pair)));
    }
    return call_shared(b, SharedOp::ObjectLiteral,
                       {b.build_iconst_i64(inst.imm_i64), b.build_iconst_i64(inline_slots),
                        b.build_iconst_i64(static_cast<int64_t>(numbers))},
                       {.args = {stage_argv(b, staged), static_cast<uint32_t>(n)}});
}

// il_lowering_literal.cpp's object.literal with the literal's numbers as
// values: `count` of them at `argv`, the key constants behind them.
Value* IlLowering::shared_object_literal_body(Builder& b, Value* literal, Value* inline_slots, Value* numbers,
                                              Value* argv, Value* count) {
    const auto imm = [&](int64_t v) { return b.build_iconst_i64(v); };
    // A block of its own name, the builder left where it was.
    const auto block = [&](const std::string& name) {
        BasicBlock* here = b.current_block();
        BasicBlock* made = b.append_block(name + std::to_string(here->parent()->next_block_id()));
        b.position_at_end(here);
        return made;
    };
    // Counts `from` down to 0 over body(i), an i64, and goes to `done`.
    const auto count_down = [&](Value* from, BasicBlock* done, const auto& body) {
        BasicBlock* head = block("each");
        BasicBlock* step = block("step");
        Value* left = b.add_block_param(head, Type::i64());
        b.build_br(head, {from});
        b.position_at_end(head);
        b.build_br_if(b.build_ne(left, imm(0)), step, done);
        b.position_at_end(step);
        Value* i = b.build_sub(left, imm(1));
        body(i);
        b.build_br(head, {i});
    };
    BasicBlock* cached = block("cached");
    BasicBlock* check = block("check");
    BasicBlock* checked = block("checked");
    BasicBlock* bump = block("bump");
    BasicBlock* fast = block("fast");
    BasicBlock* slow = block("slow");
    BasicBlock* generic = block("generic");
    BasicBlock* merge = block("merge");
    Value* refused = b.add_block_param(checked, Type::i64());
    Value* result = b.add_block_param(merge, Type::i64());
    slow->set_cold();
    generic->set_cold();

    Value* n = b.build_zext_i64(count);
    Value* cache = b.build_add(module_data_addr(b, std::string(kLiteralShapesSymbol)), b.build_mul(literal, imm(16)));
    Value* root = with_alias_class(b.build_load(Type::i64(), cache, 0), kRuntimeWordAliasClass);
    Value* shape = with_alias_class(b.build_load(Type::i64(), cache, 8), kRuntimeWordAliasClass);
    Value* root_at = b.build_select(b.build_eq(inline_slots, imm(0)), imm(BRONZE_TLS_PLAIN_SHAPE_OFF),
                                    b.build_add(b.build_mul(inline_slots, imm(8)), imm(BRONZE_TLS_PLAIN_SHAPES_OFF)));
    Value* tls_root = b.build_load(Type::i64(), b.build_add(tls_block(b), root_at), 0);
    b.build_br_if(b.build_and(b.build_eq(root, tls_root), b.build_ne(root, imm(0))), cached, slow);

    // Values that are no Number at a double slot are the runtime's.
    b.position_at_end(cached);
    Value* doubles = b.build_and(
        with_alias_class(b.build_load(Type::i64(), shape, BRONZE_ABI_SHAPE_DOUBLESLOTS_OFFSET), kRuntimeWordAliasClass),
        numbers);
    Value* memento = alloc_memento(b, 0);
    b.build_br_if(b.build_ne(doubles, imm(0)), check, brass::Span<Value* const>(), checked,
                  brass::Span<Value* const>(&doubles, 1));
    b.position_at_end(check);
    {
        BasicBlock* head = block("numbers");
        BasicBlock* step = block("number");
        Value* i = b.add_block_param(head, Type::i64());
        Value* bad = b.add_block_param(head, Type::i64());
        b.build_br(head, {imm(0), imm(0)});
        b.position_at_end(head);
        b.build_br_if(b.build_ult(i, n), step, brass::Span<Value* const>(), checked,
                      brass::Span<Value* const>(&bad, 1));
        b.position_at_end(step);
        Value* over = b.build_zext_i64(b.build_ugt(b.build_load_indexed(Type::i64(), argv, i, 8),
                                                   imm(static_cast<int64_t>(kBronzeNumberMaxBits))));
        b.build_br(head, {b.build_add(i, imm(1)), b.build_or(bad, b.build_and(b.build_shl(over, i), doubles))});
    }
    b.position_at_end(checked);
    b.build_br_if(b.build_eq(refused, imm(0)), bump, slow);

    b.position_at_end(bump);
    Value* obj = alloc_lowering_.bump_plain_object(b, shape, b.build_ne(shape, imm(0)), slow, fast, 0, nullptr, memento);
    Value* ptr = b.build_and(obj, imm(static_cast<int64_t>(kPayloadMask)));
    for (uint32_t i = 0; i < kSharedLiteralMax; ++i) {
        Value* value = b.build_load(Type::i64(), argv, static_cast<int32_t>(8 * i));
        prop_lowering_.store_value(b, b.build_add(ptr, imm(kBronzeObjSlotsOffset + 8 * static_cast<int64_t>(i))), value,
                                   kObjectSlotAliasClass, false);
        if (i + 1 == kSharedLiteralMax) {
            b.build_br(merge, {obj});
            break;
        }
        BasicBlock* next = block("store");
        b.build_br_if(b.build_ugt(n, imm(i + 1)), next, brass::Span<Value* const>(), merge,
                      brass::Span<Value* const>(&obj, 1));
        b.position_at_end(next);
    }

    // The key constants' runtime ids, a word each: from the last, as each
    // word written lies at or behind the pair it is read from.
    b.position_at_end(slow);
    Value* pairs = b.build_add(argv, b.build_shl(n, imm(3)));
    count_down(n, generic, [&](Value* i) {
        Value* key = b.build_load_indexed(Type::i32(), pairs, i, sizeof(uint32_t));
        Value* id = b.build_load_indexed(Type::i32(), b.build_func_addr(prop_lowering_.key_map_sym()),
                                         b.build_zext_i64(key), sizeof(uint32_t));
        b.build_store(Type::i64(), b.build_add(pairs, b.build_shl(i, imm(3))), 0, b.build_zext_i64(id));
    });
    b.position_at_end(generic);
    b.build_br(merge, {b.build_call("bronze_object_literal", Type::i64(),
                                    {cache, b.build_trunc_i32(inline_slots), count, argv, numbers})});
    b.position_at_end(merge);
    return result;
}

bool is_literal_il_op(BronzeOp op) {
    switch (op) {
        case BronzeOp::ObjectLiteral:
        case BronzeOp::ArrayLiteral:
        case BronzeOp::FnConstructs:
        case BronzeOp::FnInstanceShape:
        case BronzeOp::CreateThis:
        case BronzeOp::ShapeStore:
        case BronzeOp::ProtoCell:
        case BronzeOp::ProtoPublish:
        case BronzeOp::MemberCell:
        case BronzeOp::MemberClosure:
        case BronzeOp::MemberPublish:
        case BronzeOp::ConstructResult:
            return true;
        default:
            return false;
    }
}

bool IlLowering::lower_literal_instruction(const BronzeInstruction& inst, Builder& b,
                                           std::unordered_map<uint32_t, Value*>& val_map, Value*& res_val) {
    for (uint32_t id : inst.operands) {
        if (!val_map.count(id) && !module_env_regs_.count(id)) {
            return inst_error(inst, "an operand of a literal or construction form is not defined here");
        }
    }
    // The operands' bits. Bits are no root (get_val_by_id reads them from the
    // rooted, tagged value): a form that may collect before it stores them
    // (array.literal's allocation) reads them after that point, or a
    // collection that moves an operand leaves it storing the old address.
    std::vector<Value*> opd;
    const auto take_bits = [&] {
        for (uint32_t id : inst.operands) opd.push_back(ensure_type(get_val_by_id(id, b, val_map), Type::i64(), b));
    };
    if (inst.op != BronzeOp::ArrayLiteral) take_bits();
    auto need = [&](size_t n) {
        return opd.size() >= n ? true : inst_error(inst, "a construction form with too few operands");
    };

    switch (inst.op) {
        case BronzeOp::ObjectLiteral: {
            if (inst.imm_i64 < 0 || static_cast<size_t>(inst.imm_i64) >= options_.object_literals.size()) {
                return inst_error(inst, "object.literal names no literal of the module");
            }
            const TranslatorOptions::ObjectLiteralMeta& lit = options_.object_literals[inst.imm_i64];
            if (lit.keys.size() != opd.size()) return inst_error(inst, "object.literal with the wrong value count");
            // The root create.object would start from (il_alloc_lowering.cpp):
            // the default one up to its capacity, else one sized to the want.
            const uint32_t inl = lit.inline_slots <= BRONZE_ABI_OBJ_INLINE_SLOTS ? 0u
                                 : std::min<uint32_t>(lit.inline_slots, BRONZE_ABI_OBJ_OVERFLOW_SLOT);
            const uint32_t slots = inl == 0 ? BRONZE_ABI_OBJ_INLINE_SLOTS : inl;
            const int32_t root_off = inl == 0 ? BRONZE_TLS_PLAIN_SHAPE_OFF
                                              : static_cast<int32_t>(BRONZE_TLS_PLAIN_SHAPES_OFF + 8 * inl);
            if (Value* called = shared_object_literal(b, inst, inl, opd)) {
                res_val = called;
                return true;
            }
            Value* cache = b.build_add(module_data_addr(b, std::string(kLiteralShapesSymbol)),
                                       b.build_iconst_i64(inst.imm_i64 * 16));
            uint64_t numbers = 0;
            for (size_t i = 0; i < opd.size() && i < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT; ++i) {
                if (is_number_slot_key(lit.keys[i])) numbers |= uint64_t{1} << i;
            }
            if (prop_lowering_.cold_code()) {
                std::vector<Value*> staged = opd;
                for (uint32_t k : lit.keys) staged.push_back(b.build_zext_i64(get_key_id(b, k)));
                Value* argv = stage_argv(b, staged);
                res_val = b.build_call("bronze_object_literal", Type::i64(),
                                       {cache, b.build_iconst_i32(static_cast<int32_t>(inl)),
                                        b.build_iconst_i32(static_cast<int32_t>(opd.size())), argv,
                                        b.build_iconst_i64(static_cast<int64_t>(numbers))});
                return true;
            }
            Function* fn = b.current_block()->parent();
            const std::string p = "objlit_" + std::to_string(fn->next_block_id());
            BasicBlock* cur = b.current_block();
            BasicBlock* fast = b.append_block(p + "_fast");
            BasicBlock* slow = b.append_block(p + "_slow");
            BasicBlock* merge = b.append_block(p + "_merge");
            Value* result = b.add_block_param(merge, Type::i64());
            slow->set_cold();
            b.position_at_end(cur);

            Value* root = with_alias_class(b.build_load(Type::i64(), cache, 0), kRuntimeWordAliasClass);
            Value* shape = with_alias_class(b.build_load(Type::i64(), cache, 8), kRuntimeWordAliasClass);
            Value* tls_root = b.build_load(Type::i64(), tls_block(b), root_off);
            Value* ok = b.build_and(b.build_eq(root, tls_root), b.build_ne(root, b.build_iconst_i64(0)));
            // The positions under a key this module made eligible for a
            // double slot (il.h Module::numberSlotKeys): the runtime caches
            // a shape keeping such a slot a double one only at these
            // (`numbers`, runtime/literal.cpp), and a double slot takes only
            // a Number, so the fast path is for an object whose every value
            // there that is not known a Number is one.
            std::vector<size_t> tested;
            for (size_t i = 0; i < opd.size() && i < BRONZE_ABI_SHAPE_DOUBLE_SLOT_LIMIT; ++i) {
                if (!is_number_slot_key(lit.keys[i])) continue;
                if (boxed_f64_source(opd[i]) == nullptr) tested.push_back(i);
            }
            if (!tested.empty()) {
                BasicBlock* here = b.current_block();
                BasicBlock* check = b.append_block(p + "_repr");
                b.position_at_end(here);
                b.build_br_if(ok, check, slow);
                b.position_at_end(check);
                Value* doubles = with_alias_class(b.build_load(Type::i64(), shape, BRONZE_ABI_SHAPE_DOUBLESLOTS_OFFSET),
                                                  kRuntimeWordAliasClass);
                Value* refused = b.build_iconst_i64(0);
                for (size_t i : tested) {
                    Value* not_number = b.build_zext_i64(
                        b.build_ugt(opd[i], b.build_iconst_i64(static_cast<int64_t>(kBronzeNumberMaxBits))));
                    refused = b.build_or(refused, b.build_shl(not_number, b.build_iconst_i64(static_cast<int64_t>(i))));
                }
                ok = b.build_eq(b.build_and(refused, doubles), b.build_iconst_i64(0));
            }
            // Every object from bump_plain_object is either pretenured (card
            // already dirty and grey while marking) or freshly bumped in young
            // eden, so the stores filling it before any GC point never need a
            // write barrier.
            Value* site = pretenure_site(b, inst.slow_site);
            Value* obj = alloc_lowering_.bump_plain_object(b, shape, ok, slow, fast, slots, site,
                                                           alloc_memento(b, inst.slow_site));
            Value* ptr = b.build_and(obj, b.build_iconst_i64(static_cast<int64_t>(kPayloadMask)));
            for (size_t i = 0; i < opd.size(); ++i) {
                Value* addr = b.build_add(ptr, b.build_iconst_i64(kBronzeObjSlotsOffset + 8 * static_cast<int64_t>(i)));
                prop_lowering_.store_value(b, addr, opd[i], kObjectSlotAliasClass, false);
            }
            b.build_br(merge, {obj});

            // The values, then the runtime key ids, one word each.
            b.position_at_end(slow);
            std::vector<Value*> staged = opd;
            for (uint32_t k : lit.keys) staged.push_back(b.build_zext_i64(get_key_id(b, k)));
            Value* argv = stage_argv(b, staged);
            b.build_br(merge, {b.build_call("bronze_object_literal", Type::i64(),
                                            {cache, b.build_iconst_i32(static_cast<int32_t>(inl)),
                                             b.build_iconst_i32(static_cast<int32_t>(opd.size())), argv,
                                             b.build_iconst_i64(static_cast<int64_t>(numbers))})});
            b.position_at_end(merge);
            res_val = result;
            return true;
        }
        case BronzeOp::ArrayLiteral: {
            const uint32_t n = static_cast<uint32_t>(inst.operands.size());
            if ((use_shared_ops() || prop_lowering_.cold_code()) && n <= kStagedArrayLiteralMax) {
                take_bits();
                Value* argv = stage_argv(b, opd);
                res_val = b.build_call("bronze_array_literal", Type::i64(),
                                       {b.build_iconst_i32(static_cast<int32_t>(n)), argv});
                return true;
            }
            Value* arr = alloc_lowering_.lower_create_array(b, b.build_iconst_i32(static_cast<int32_t>(n)), n);
            take_bits();
            if (n != 0) {
                Value* ptr = b.build_and(arr, b.build_iconst_i64(static_cast<int64_t>(kPayloadMask)));
                Value* elems = with_alias_class(b.build_load(Type::i64(), ptr, BRONZE_ABI_ARRAY_ELEMS_OFFSET),
                                                kArrayHeaderAliasClass);
                Value* base = b.build_and(elems, b.build_iconst_i64(static_cast<int64_t>(kPayloadMask)));
                for (uint32_t i = 0; i < n; ++i) {
                    Value* addr = b.build_add(base, b.build_iconst_i64(kBronzeHdrBytes + 8 * static_cast<int64_t>(i)));
                    const bool primitive =
                        is_primitive_value(inst.operands[i]) || prop_lowering_.is_known_non_ref(opd[i]);
                    // Small array literals (n <= 64) are freshly allocated in young eden with
                    // zero GC points before element initialization, so no write barrier is needed.
                    prop_lowering_.store_value(b, addr, opd[i], kBoxedElementAliasClass, (n > 64) && !primitive);
                }
                // A literal whose every element is a Number is born NUMBERS
                // (runtime/array.h): n compares here, where the first read
                // would otherwise call the claim to scan it. Longer literals
                // are left to the claim.
                constexpr uint32_t kBornNumbersMax = 16;
                const bool boxed = std::all_of(opd.begin(), opd.end(), [](Value* v) { return v->type() == Type::i64(); });
                if (n <= kBornNumbersMax && boxed) {
                    Value* all = nullptr;
                    for (uint32_t i = 0; i < n; ++i) {
                        Value* is_num = b.build_ult(opd[i], b.build_iconst_i64(static_cast<int64_t>(kBronzeNumberMaxBits + 1)));
                        all = all == nullptr ? is_num : b.build_and(all, is_num);
                    }
                    // The fresh array's bits word is 0 on both of
                    // lower_create_array's paths (n > 0), so the word is
                    // stored, not read back and or-ed: a 32-bit reload of
                    // the 64-bit word the allocation just stored stalled.
                    Value* numbers = b.build_select(all, b.build_iconst_i32(BRONZE_ABI_ARRAY_BIT_NUMBERS), b.build_iconst_i32(0));
                    b.build_store(Type::i32(), ptr, BRONZE_ABI_ARRAY_BITS_OFFSET, numbers)
                        ->set_alias_class(kArrayHeaderAliasClass);
                    constexpr int32_t kNumBlockLow = static_cast<int32_t>(
                        (uint32_t{BRONZE_ABI_OBJ_FLAGS_NUMBER_BLOCK} << 16) | uint32_t{BRONZE_ABI_TAG_OBJECT});
                    constexpr int32_t kValBlockLow = static_cast<int32_t>(
                        (uint32_t{BRONZE_ABI_OBJ_FLAGS_VALUE_BLOCK} << 16) | uint32_t{BRONZE_ABI_TAG_OBJECT});
                    Value* block_low =
                        b.build_select(all, b.build_iconst_i32(kNumBlockLow), b.build_iconst_i32(kValBlockLow));
                    b.build_store(Type::i32(), base, 0, block_low);
                }
            }
            res_val = arr;
            return true;
        }
        // bool = fn.constructs %f: %f (a function, by a dominating fn.code_is)
        // is of this realm, vetted for `new` (bronze_construct took its plain
        // path for it) and has its instance shape.
        case BronzeOp::FnConstructs: {
            if (!need(1)) return false;
            Value* ptr = object_address(b, opd[0]);
            Value* word = b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_FLAGS_WORD_OFFSET);
            Value* realm = b.build_shl(b.build_load(Type::i64(), tls_block(b), BRONZE_TLS_REALM_SLOT_OFF),
                                       b.build_iconst_i64(BRONZE_ABI_FN_REALM_SHIFT));
            const uint64_t mask = kRealmMask | (uint64_t{0xFF} << kVetShift);
            Value* masked = b.build_and(word, b.build_iconst_i64(static_cast<int64_t>(mask)));
            Value* vetted = b.build_eq(masked, b.build_or(realm, b.build_iconst_i64(int64_t{1} << kVetShift)));
            Value* shape = b.build_load(Type::i64(), ptr, BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET);
            Value* fast_ok = b.build_and(vetted, b.build_ne(shape, b.build_iconst_i64(0)));

            Function* fn = b.current_block()->parent();
            const std::string p = "fnconstructs_" + std::to_string(fn->next_block_id());
            BasicBlock* cur = b.current_block();
            BasicBlock* slow = b.append_block(p + "_slow");
            BasicBlock* merge = b.append_block(p + "_merge");
            Value* result = b.add_block_param(merge, fast_ok->type());
            slow->set_cold();
            b.position_at_end(cur);
            b.build_br_if(fast_ok, merge, {fast_ok}, slow, {});

            b.position_at_end(slow);
            Value* vet = b.build_call("bronze_vet_construct", Type::i64(), {opd[0]});
            b.build_br(merge, {b.build_ne(vet, b.build_iconst_i64(0))});

            b.position_at_end(merge);
            res_val = result;
            return true;
        }
        // ptr = fn.instance_shape %f: the instance shape word.
        case BronzeOp::FnInstanceShape: {
            if (!need(1)) return false;
            res_val = b.build_load(Type::i64(), object_address(b, opd[0]), BRONZE_ABI_FN_INSTANCE_SHAPE_OFFSET);
            if (auto* li = res_val->defining_instruction()) li->set_non_moving_load(true);
            return true;
        }
        // dynamic = create.this %f, %shape: a plain object of %f's instance
        // shape %shape, bump-allocated, else made by bronze_create_this.
        case BronzeOp::CreateThis: {
            if (!need(2)) return false;
            Function* fn = b.current_block()->parent();
            const std::string p = "newthis_" + std::to_string(fn->next_block_id());
            BasicBlock* cur = b.current_block();
            BasicBlock* fast = b.append_block(p + "_fast");
            BasicBlock* slow = b.append_block(p + "_slow");
            BasicBlock* merge = b.append_block(p + "_merge");
            Value* result = b.add_block_param(merge, Type::i64());
            slow->set_cold();
            b.position_at_end(cur);
            Value* obj = alloc_lowering_.bump_plain_object(b, opd[1], b.build_ne(opd[1], b.build_iconst_i64(0)),
                                                           slow, fast, 0, pretenure_site(b, inst.slow_site),
                                                           alloc_memento(b, inst.slow_site));
            b.build_br(merge, {obj});
            b.position_at_end(slow);
            b.build_br(merge, {b.build_call("bronze_create_this", Type::i64(), {opd[0]})});
            b.position_at_end(merge);
            res_val = result;
            return true;
        }
        // shape.store %obj, %shape: the object's shape word.
        case BronzeOp::ShapeStore: {
            if (!need(2)) return false;
            with_alias_class(b.build_store(Type::i64(), object_address(b, opd[0]), BRONZE_ABI_OBJ_SHAPE_OFFSET, opd[1]),
                             kShapeWordAliasClass);
            return true;
        }
        // bool = proto.cell <c>: the cell's stamp is the thread's epoch,
        // self-warming once on miss before returning whether it holds.
        case BronzeOp::ProtoCell: {
            if (inst.imm_i64 < 0 || static_cast<size_t>(inst.imm_i64) >= options_.proto_cells.size()) {
                return inst_error(inst, "proto.cell names no cell of the module");
            }
            const TranslatorOptions::ProtoCellMeta& c = options_.proto_cells[inst.imm_i64];
            Value* cells = module_data_addr(b, std::string(kProtoCellsSymbol));
            const int32_t offset = static_cast<int32_t>(inst.imm_i64 * 8);
            Value* stamp = with_alias_class(b.build_load(Type::i64(), cells, offset), kRuntimeWordAliasClass);
            Value* tls = tls_block(b);
            Value* epoch = b.build_load(Type::i64(), tls, BRONZE_TLS_PROTO_EPOCH_OFF);
            Value* fast_hit = b.build_eq(stamp, epoch);

            Function* fn = b.current_block()->parent();
            const std::string p = "protocell_" + std::to_string(fn->next_block_id());
            BasicBlock* cur = b.current_block();
            BasicBlock* slow = b.append_block(p + "_slow");
            BasicBlock* merge = b.append_block(p + "_merge");
            Value* result = b.add_block_param(merge, fast_hit->type());
            slow->set_cold();
            b.position_at_end(cur);
            b.build_br_if(fast_hit, merge, {fast_hit}, slow, {});

            b.position_at_end(slow);
            Value* cell = b.build_add(cells, b.build_iconst_i64(inst.imm_i64 * 8));
            Value* shapes = module_data_addr(b, std::string(kShapeCellsSymbol));
            Value* from = b.build_load(Type::i64(), shapes, static_cast<int32_t>(c.from_cell * 8));
            Value* to = b.build_load(Type::i64(), shapes, static_cast<int32_t>(c.to_cell * 8));
            b.build_call("bronze_transition_publish", Type::void_type(),
                         {cell, from, get_key_id(b, c.key_index), to, b.build_iconst_i32(c.slot)});
            Value* stamp2 = with_alias_class(b.build_load(Type::i64(), cells, offset), kRuntimeWordAliasClass);
            Value* epoch2 = b.build_load(Type::i64(), tls_block(b), BRONZE_TLS_PROTO_EPOCH_OFF);
            b.build_br(merge, {b.build_eq(stamp2, epoch2)});

            b.position_at_end(merge);
            res_val = result;
            return true;
        }
        // proto.publish <c>: bronze_transition_publish with the cell's two
        // shapes as the shape cells hold them now.
        case BronzeOp::ProtoPublish: {
            if (inst.imm_i64 < 0 || static_cast<size_t>(inst.imm_i64) >= options_.proto_cells.size()) {
                return inst_error(inst, "proto.publish names no cell of the module");
            }
            const TranslatorOptions::ProtoCellMeta& c = options_.proto_cells[inst.imm_i64];
            Value* cells = module_data_addr(b, std::string(kProtoCellsSymbol));
            Value* cell = b.build_add(cells, b.build_iconst_i64(inst.imm_i64 * 8));
            Value* shapes = module_data_addr(b, std::string(kShapeCellsSymbol));
            Value* from = b.build_load(Type::i64(), shapes, static_cast<int32_t>(c.from_cell * 8));
            Value* to = b.build_load(Type::i64(), shapes, static_cast<int32_t>(c.to_cell * 8));
            b.build_call("bronze_transition_publish", Type::void_type(),
                         {cell, from, get_key_id(b, c.key_index), to, b.build_iconst_i32(c.slot)});
            return true;
        }
        // ptr = member.cell <c>: the cell's shape word.
        case BronzeOp::MemberCell: {
            Value* cells = module_data_addr(b, std::string(kMemberCellsSymbol));
            res_val = with_alias_class(b.build_load(Type::i64(), cells, static_cast<int32_t>(inst.imm_i64 * 24)),
                                       kRuntimeWordAliasClass);
            return true;
        }
        // dynamic = member.closure <c>: the cell's resolved closure FunctionHeader*.
        case BronzeOp::MemberClosure: {
            Value* cells = module_data_addr(b, std::string(kMemberCellsSymbol));
            res_val = with_alias_class(
                b.build_load(Type::i64(), cells, static_cast<int32_t>(inst.imm_i64 * 24 + 16)),
                kRuntimeWordAliasClass);
            return true;
        }
        // member.publish %recv, <c>: bronze_member_cell_publish with the
        // cell's function's code word (0 for an absent cell, the holder's
        // place for a data cell) and its group.
        case BronzeOp::MemberPublish: {
            if (!need(1)) return false;
            if (inst.imm_i64 < 0 || static_cast<size_t>(inst.imm_i64) >= options_.member_cells.size()) {
                return inst_error(inst, "member.publish names no member cell of the module");
            }
            const TranslatorOptions::MemberCellMeta& c = options_.member_cells[inst.imm_i64];
            const bool function = c.kind != kMemberKindAbsent && c.kind != kMemberKindData;
            if (function && (inst.index >= resolved_names_.size() || resolved_names_[inst.index].empty())) {
                return inst_error(inst, "member.publish names no function");
            }
            Value* cells = module_data_addr(b, std::string(kMemberCellsSymbol));
            Value* cell = b.build_add(cells, b.build_iconst_i64(inst.imm_i64 * 24));
            BasicBlock* bb_cur = b.current_block();
            Function* mir_fn = bb_cur->parent();
            BasicBlock* bb_call = b.append_block("mpub_call_" + std::to_string(mir_fn->next_block_id()));
            BasicBlock* bb_done = b.append_block("mpub_done_" + std::to_string(mir_fn->next_block_id()));
            bb_call->set_cold();
            b.position_at_end(bb_cur);
            Value* cell_shape =
                with_alias_class(b.build_load(Type::i64(), cell, 0), kRuntimeWordAliasClass);
            Value* cell_epoch =
                with_alias_class(b.build_load(Type::i64(), cell, 8), kRuntimeWordAliasClass);
            Value* cur_epoch = b.build_load(Type::i64(), tls_block(b), BRONZE_TLS_PROTO_EPOCH_OFF);
            Value* already_filled = b.build_and(b.build_ugt(cell_shape, b.build_iconst_i64(6)),
                                                b.build_eq(cell_epoch, cur_epoch));
            b.build_br_if(already_filled, bb_done, bb_call);
            b.position_at_end(bb_call);
            Value* group = b.build_add(cells, b.build_iconst_i64(int64_t{c.group} * 24));
            const std::string& resolvedName = function ? resolved_names_[inst.index] : std::string();
            const bool isHostGeneric = function && resolvedName.rfind("__bronze_host_generic_", 0) == 0;
            Value* code = isHostGeneric               ? b.build_call(resolvedName, Type::i64(), {})
                          : function                  ? b.build_func_addr("__wrapper_" + resolvedName)
                          : c.kind == kMemberKindData ? b.build_iconst_i64(c.place)
                                                      : b.build_iconst_i64(0);
            b.build_call("bronze_member_cell_publish", Type::void_type(),
                         {opd[0], get_key_id(b, c.key_index), cell, code, b.build_iconst_i32(static_cast<int32_t>(c.kind)),
                          group, b.build_iconst_i32(static_cast<int32_t>(c.group_size))});
            b.build_br(bb_done);
            b.position_at_end(bb_done);
            return true;
        }
        // dynamic = construct.result %r, %this.
        //   xor ; cmp 1<<48 ; cmovb
        case BronzeOp::ConstructResult: {
            if (!need(2)) return false;
            Value* is_obj = b.build_ult(b.build_xor(opd[0], b.build_iconst_i64(static_cast<int64_t>(kObjectTagBits))),
                                        b.build_iconst_i64(int64_t{1} << 48));
            res_val = b.build_select(is_obj, opd[0], opd[1]);
            return true;
        }
        default:
            return inst_error(inst, "not a literal or construction form");
    }
}

}  // namespace il2mir
